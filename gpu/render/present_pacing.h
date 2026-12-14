// SPDX-License-Identifier: GPL-2.0-or-later
// Pure, zero-Vulkan present-pacing engine for Mailbox, Immediate, and FIFO swapchains.
//
// Eliminates two distinct frame-pacing failure modes observed in real captures:
//   1. FIFO burst/stall sawtooth (e.g. AMD Windows, where Mailbox is unsupported and Swapchain
//      falls back to 3-image FIFO): without WaitRendered + present pacing on FIFO, bb:Present
//      shoves frames into the 3-image ring 0.7..2 ms apart until full, then blocks 16..22 ms in
//      vkAcquireNextImageKHR waiting on VBlank.
//      - When capped strictly below display_hz (e.g. 90@120 Hz, 60@120 Hz, VRR Hz-3), Mode::FullCap
//        paces presents evenly at the exact cap period so FIFO depth stays <= 1 and Acquire never
//        blocks.
//      - When uncapped or capped at/above display_hz on FIFO (e.g. 120@120 Hz, 60@60 Hz),
//        Mode::FifoAtRefresh runs WaitRendered + a VBlank-safe minimum inter-present floor
//        (11/12 of refresh period, safely faster than 59.94/119.88 Hz crystals so VBlank never
//        beats or halves FPS while eliminating 0.7 ms bursts and 3-frame FIFO pileups).
//   2. Per-frame CPU/GPU jitter under a cap (especially on older 6-core CPUs): tracks rolling p98
//      of pipelined end-to-end latency (ready_ns - sim_start_ns) anchored around p50 so multi-stage
//      pipelines (where done_ns can exceed 1 frame period) smooth cleanly without clamping to 0,
//      combined with gentle period - period/128 zero-backlog recovery after hitches (preventing
//      post-spike catch-up racing above refresh rate that drops Mailbox frames or dents 90 FPS).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Vulkan::PresentPacing {

enum class Mode : std::uint8_t {
    Off = 0,
    FullCap = 1,
    FifoAtRefresh = 2,
};

struct Selection {
    Mode mode = Mode::Off;
    std::uint64_t period_ns = 0;
};

/// Optional hardware VBlank phase anchor (populated on Windows non-VRR FIFO via
/// D3DKMTWaitForVerticalBlankEvent). When `active` and `period_ns` is an integer multiple >= 2x of
/// `refresh_ns` (e.g. 60@120 Hz, 60@180 Hz, 60@240 Hz), snaps paced FullCap targets to `phase_frac`
/// (default +25%) after VBlank so normal jitter never crosses a VBlank edge into 8.3/25 ms judder.
struct VblankAnchor {
    std::uint64_t last_vblank_ns = 0; ///< Monotonic timestamp of the latest hardware VBlank
    std::uint64_t refresh_ns = 0;     ///< Smoothed hardware VBlank interval (ns), 0 if unknown/VRR
    double phase_frac = 0.25;         ///< Target phase within refresh interval (0.25 = +25% post-VBlank)
    bool active = false;
};

/// Returns true when `vb` is an active, fresh hardware VBlank anchor and `period_ns` matches an
/// integer divisor >= 2x of `vb.refresh_ns` (e.g. 60@120, 60@180, 72@144, 30@60 Hz). Writes the
/// integer divisor to `out_divisor`. Non-multiples (90@120 Hz) and 1x (FifoAtRefresh) return false.
inline bool MatchVblankDivisor(std::uint64_t ref_ns, std::uint64_t period_ns,
                               const VblankAnchor& vb, double& out_divisor) noexcept {
    if (!vb.active || vb.refresh_ns == 0ull || vb.last_vblank_ns == 0ull || period_ns == 0ull) {
        return false;
    }
    const std::uint64_t age_ns =
        (ref_ns >= vb.last_vblank_ns) ? (ref_ns - vb.last_vblank_ns) : (vb.last_vblank_ns - ref_ns);
    if (age_ns > 150'000'000ull) {
        return false;
    }
    const double r = static_cast<double>(vb.refresh_ns);
    const double k = std::round(static_cast<double>(period_ns) / r);
    if (k < 2.0 || std::fabs(static_cast<double>(period_ns) - k * r) >= r * 0.02 * k) {
        return false;
    }
    out_divisor = k;
    return true;
}

/// Snaps `target_ns` onto the nearest safe post-VBlank phase when `period_ns` is an integer
/// multiple >= 2x of `vb.refresh_ns`. Never returns < `ready_ns` or > `ready_ns + max_hold_ns`.
inline std::uint64_t SnapTargetToVblankPhase(std::uint64_t target_ns, std::uint64_t ready_ns,
                                             std::uint64_t period_ns, std::uint64_t max_hold_ns,
                                             const VblankAnchor& vb) noexcept {
    double k = 0.0;
    if (target_ns < vb.last_vblank_ns || !MatchVblankDivisor(target_ns, period_ns, vb, k)) {
        return target_ns;
    }
    const double r = static_cast<double>(vb.refresh_ns);
    const double frac = std::clamp(vb.phase_frac, 0.05, 0.50);
    const double phase0 = static_cast<double>(vb.last_vblank_ns) + r * frac;
    const double m = std::round((static_cast<double>(target_ns) - phase0) / r);
    const double snapped_d = phase0 + m * r;
    if (snapped_d <= 0.0) {
        return target_ns;
    }
    std::uint64_t snapped_ns = static_cast<std::uint64_t>(snapped_d);
    if (snapped_ns < ready_ns) {
        // Ready already passed the target +25% slot: if still safely before the next VBlank
        // cliff (< +80% of refresh), present immediately at ready_ns; only step to the next
        // +25% slot if ready_ns landed right on the VBlank cliff (>= +80%).
        const std::uint64_t late_ns = ready_ns - snapped_ns;
        const std::uint64_t cliff_ns = static_cast<std::uint64_t>(r * 0.55);
        if (late_ns < cliff_ns) {
            return ready_ns;
        }
        snapped_ns += vb.refresh_ns;
    }
    const std::uint64_t cap_ns = ready_ns + max_hold_ns;
    return std::max(ready_ns, std::min(snapped_ns, cap_ns));
}

/// Selects the active present-pacing mode and base period (ns) for a swapchain present slot.
inline constexpr Selection SelectMode(bool is_fifo, std::uint64_t target_period_ns, int display_hz,
                                      std::uint64_t fg_slot_period_ns, bool present_pacing_enabled,
                                      bool loading_burst) noexcept {
    if (loading_burst) {
        return {Mode::Off, 0ull};
    }
    if (fg_slot_period_ns > 0ull) {
        // Non-FIFO Frame Generation paces interpolated & real slots on a unified monotonic grid;
        // FIFO Frame Generation keeps its dedicated VSync post-interp slot wait in Presenter::Present.
        return is_fifo ? Selection{Mode::Off, 0ull} : Selection{Mode::FullCap, fg_slot_period_ns};
    }
    if (!present_pacing_enabled) {
        return {Mode::Off, 0ull};
    }
    if (!is_fifo) {
        return (target_period_ns > 0ull) ? Selection{Mode::FullCap, target_period_ns}
                                         : Selection{Mode::Off, 0ull};
    }
    // FIFO / FIFO_RELAXED:
    const std::uint64_t vblank_ns =
        (display_hz > 0) ? (1'000'000'000ull / static_cast<std::uint64_t>(display_hz)) : 0ull;
    // Cap strictly below monitor refresh rate (>2% margin covers 59.94/119.88 Hz fractional rates
    // while catching 117@120 / 140@144 VRR caps and 60/90@120 Hz caps cleanly).
    if (target_period_ns > 0ull &&
        (vblank_ns == 0ull || target_period_ns > vblank_ns + (vblank_ns / 50ull))) {
        return {Mode::FullCap, target_period_ns};
    }
    const std::uint64_t base_ns = (vblank_ns > 0ull) ? vblank_ns : target_period_ns;
    if (base_ns > 0ull) {
        return {Mode::FifoAtRefresh, base_ns};
    }
    return {Mode::Off, 0ull};
}

class Pacer {
public:
    static constexpr std::size_t kWindow = 120;
    static constexpr std::size_t kPercentile = 98;
    static constexpr std::uint64_t kMarginNs = 150'000ull;        // +0.15 ms above p98
    static constexpr std::uint64_t kHeadroomNs = 500'000ull;      // keep extra hold < period - 0.5 ms
    static constexpr std::uint64_t kFallDivisor = 400ull;         // lead decays period/400 per frame
    static constexpr std::uint64_t kMaxDoneSampleNs = 150'000'000ull;
    static constexpr std::uint64_t kMaxSingleHoldNs = 25'000'000ull;

    void Reset() noexcept {
        count_ = 0;
        next_ = 0;
        lead_ns_ = 0;
        has_lead_ = false;
        last_shown_ns_ = 0;
        has_last_shown_ = false;
        vblank_slot_ns_ = 0;
        has_vblank_slot_ = false;
        last_mode_ = Mode::Off;
        last_period_ns_ = 0;
    }

    /// Computes the earliest monotonic timestamp (ns) at which the ready frame should proceed to
    /// swapchain present. Always returns >= `ready_ns`.
    std::uint64_t ComputeTarget(std::uint64_t sim_start_ns, std::uint64_t ready_ns, Mode mode,
                                std::uint64_t period_ns, std::uint32_t queued_before,
                                const VblankAnchor* vblank = nullptr) noexcept {
        if (mode == Mode::Off || period_ns == 0ull) {
            return ready_ns;
        }
        const bool period_changed =
            last_period_ns_ == 0ull ||
            (sim_start_ns != 0ull
                 ? (period_ns != last_period_ns_)
                 : ((period_ns > last_period_ns_ ? period_ns - last_period_ns_
                                                 : last_period_ns_ - period_ns) >
                    period_ns / 5ull));
        if (mode != last_mode_ || period_changed) {
            Reset();
            last_mode_ = mode;
            last_period_ns_ = period_ns;
        } else {
            last_period_ns_ = period_ns;
        }

        if (mode == Mode::FifoAtRefresh) {
            if (!has_last_shown_) {
                return ready_ns;
            }
            // 11/12 (~91.7%) of VBlank prevents 0.7 ms back-to-back FIFO bursts while staying
            // comfortably faster than 59.94 / 119.88 / 239.76 Hz displays (zero VBlank beats).
            const std::uint64_t min_step_ns =
                (queued_before >= 2u) ? (period_ns - period_ns / 6ull)
                                      : (period_ns - period_ns / 12ull);
            const std::uint64_t spaced_ns = last_shown_ns_ + min_step_ns;
            const std::uint64_t capped_ns = std::min(spaced_ns, ready_ns + min_step_ns);
            return std::max(ready_ns, capped_ns);
        }

        // Mode::FullCap — rigid hardware VBlank phase grid for integer-divisor non-VRR FIFO caps
        // (e.g. 60@120/180/240 Hz, 72@144 Hz, 30@60 Hz). Runs a single controller:
        //   next_slot = prev_slot + k * refresh_ns (re-anchored to hardware VBlank + phase_frac)
        // completely independent of queue-depth drain heuristics (`queued_before == 1..2`), which
        // previously fought VBlank snapping in a 14.59 <-> 18.75 ms (8.3 <-> 25 ms DC) ping-pong.
        double vblank_divisor = 0.0;
        if (vblank && MatchVblankDivisor(ready_ns, period_ns, *vblank, vblank_divisor)) {
            const double r = static_cast<double>(vblank->refresh_ns);
            const double frac = std::clamp(vblank->phase_frac, 0.05, 0.50);
            const double phase0 = static_cast<double>(vblank->last_vblank_ns) + r * frac;
            const std::uint64_t cliff_ns = static_cast<std::uint64_t>(r * 0.55);

            auto snap_ready_to_phase = [&](std::uint64_t t_ns, std::uint64_t& out_slot_ns) noexcept {
                const double m = std::floor((static_cast<double>(t_ns) - phase0) / r);
                const double s_d = phase0 + m * r;
                if (s_d <= 0.0) {
                    out_slot_ns = t_ns;
                    return t_ns;
                }
                const std::uint64_t s0 = static_cast<std::uint64_t>(std::llround(s_d));
                if (t_ns >= s0 && (t_ns - s0) < cliff_ns) {
                    // Safely between +phase_frac and +80% of refresh: present now and anchor the
                    // grid to this refresh's +phase_frac so the next frame lands on +k refreshes.
                    out_slot_ns = s0;
                    return t_ns;
                }
                const std::uint64_t s1 =
                    static_cast<std::uint64_t>(std::llround(phase0 + (m + 1.0) * r));
                out_slot_ns = s1;
                return std::max(t_ns, s1);
            };

            // If vkQueuePresentKHR itself blocked a full refresh past our previous grid slot (e.g.
            // swapchain stall / alt-tab), re-anchor the grid from the post-stall completion time.
            if (has_vblank_slot_ && has_last_shown_ &&
                last_shown_ns_ > vblank_slot_ns_ + vblank->refresh_ns) {
                const double m = std::round((static_cast<double>(last_shown_ns_) - phase0) / r);
                const double anchored_d = phase0 + m * r;
                if (anchored_d > 0.0) {
                    vblank_slot_ns_ = static_cast<std::uint64_t>(std::llround(anchored_d));
                }
            }

            if (!has_vblank_slot_) {
                std::uint64_t slot_ns = ready_ns;
                const std::uint64_t target_ns = snap_ready_to_phase(ready_ns, slot_ns);
                vblank_slot_ns_ = slot_ns;
                has_vblank_slot_ = true;
                return target_ns;
            }

            // Steady-state rigid grid: advance by k refreshes (or k - 1 once strictly on runaway
            // backlog queued_before >= 3, e.g. 60.00 Hz sim feeding a 59.94 Hz / 119.88 Hz panel).
            const double step_refreshes =
                (queued_before >= 3u && vblank_divisor >= 2.0) ? (vblank_divisor - 1.0)
                                                               : vblank_divisor;
            const double raw_next_d = static_cast<double>(vblank_slot_ns_) + step_refreshes * r;
            const double m_next = std::round((raw_next_d - phase0) / r);
            const std::uint64_t next_slot_ns =
                (phase0 + m_next * r > 0.0)
                    ? static_cast<std::uint64_t>(std::llround(phase0 + m_next * r))
                    : ready_ns;

            if (ready_ns <= next_slot_ns) {
                const std::uint64_t max_grid_hold_ns =
                    std::min<std::uint64_t>(
                        kMaxSingleHoldNs,
                        static_cast<std::uint64_t>(std::llround(vblank_divisor * r)) +
                            (vblank->refresh_ns / 2ull));
                if (next_slot_ns - ready_ns <= max_grid_hold_ns) {
                    vblank_slot_ns_ = next_slot_ns;
                    return next_slot_ns;
                }
            }

            // Frame arrived late (past next_slot_ns, e.g. heavy GPU spike): present cleanly on the
            // current/next safe VBlank window and resume the rigid grid from that refresh slot.
            std::uint64_t late_slot_ns = ready_ns;
            const std::uint64_t target_ns = snap_ready_to_phase(ready_ns, late_slot_ns);
            vblank_slot_ns_ = late_slot_ns;
            return target_ns;
        }
        has_vblank_slot_ = false;

        // Mode::FullCap (non-VBlank-locked: Mailbox, Immediate, VRR, or non-divisor FIFO like 90@120)
        const std::uint64_t headroom_ns = std::min<std::uint64_t>(kHeadroomNs, period_ns / 16ull);
        const std::uint64_t budget_ns =
            std::min<std::uint64_t>(
                (period_ns > headroom_ns) ? (period_ns - headroom_ns) : 0ull, kMaxSingleHoldNs);

        std::uint64_t from_start_ns = ready_ns;
        if (sim_start_ns != 0ull && ready_ns >= sim_start_ns) {
            const std::uint64_t done_ns = ready_ns - sim_start_ns;
            if (done_ns <= kMaxDoneSampleNs) {
                samples_[next_] = done_ns;
                next_ = (next_ + 1u) % kWindow;
                if (count_ < kWindow) {
                    ++count_;
                }
                std::array<std::uint64_t, kWindow> sorted{};
                std::copy_n(samples_.begin(), count_, sorted.begin());
                const std::size_t rank_p50 = count_ / 2u;
                std::nth_element(sorted.begin(), sorted.begin() + rank_p50,
                                 sorted.begin() + count_);
                const std::uint64_t p50_ns = sorted[rank_p50];

                const std::size_t rank_p98 = std::min(count_ - 1u, (count_ * kPercentile) / 100u);
                std::nth_element(sorted.begin(), sorted.begin() + rank_p98,
                                 sorted.begin() + count_);
                const std::uint64_t p98_ns = sorted[rank_p98];

                // Anchor lead cap to p50 + budget so multi-stage pipelined renderers (where
                // ready_ns - sim_start_ns can be 1.5..2.5x period) still smooth variance cleanly.
                const std::uint64_t max_lead_ns = p50_ns + budget_ns;
                const std::uint64_t target_lead_ns = std::min(p98_ns + kMarginNs, max_lead_ns);
                if (!has_lead_ || target_lead_ns >= lead_ns_) {
                    lead_ns_ = target_lead_ns;
                    has_lead_ = true;
                } else {
                    const std::uint64_t step_down =
                        std::max<std::uint64_t>(period_ns / kFallDivisor, 1ull);
                    lead_ns_ = (lead_ns_ > target_lead_ns + step_down) ? (lead_ns_ - step_down)
                                                                       : target_lead_ns;
                }
            }
            if (has_lead_) {
                from_start_ns = sim_start_ns + lead_ns_;
            }
        }

        std::uint64_t spaced_ns = ready_ns;
        if (has_last_shown_) {
            // When there is no queued present backlog (queued_before == 0), recover post-spike
            // phase drift gently (-0.78%: 5.836 ms @ 170 Hz, 11.024 ms @ 90 Hz, 16.536 ms @ 60 Hz)
            // instead of -3.125% (5.698 ms = 175.5 FPS on 170 Hz!), which overtook VBlank and
            // caused Mailbox frame drops verified via VK_EXT_present_timing. Keep faster drain
            // strictly when a real present-queue backlog exists (queued_before >= 1).
            std::uint64_t min_step_ns = period_ns - (period_ns / 128ull);
            if (queued_before >= 2u) {
                min_step_ns = period_ns - (period_ns / 8ull);
            } else if (queued_before == 1u) {
                min_step_ns =
                    (sim_start_ns == 0ull) ? (period_ns - (period_ns / 20ull))
                                           : (period_ns - (period_ns / 32ull));
            }
            spaced_ns = last_shown_ns_ + min_step_ns;
        }

        std::uint64_t desired_ns = ready_ns;
        if (sim_start_ns != 0ull && queued_before < 2u) {
            desired_ns = std::max(from_start_ns, spaced_ns);
        } else if (has_last_shown_) {
            desired_ns = spaced_ns;
        }

        const std::uint64_t max_hold_ns = (queued_before >= 2u) ? (budget_ns / 2ull) : budget_ns;
        desired_ns = std::min(desired_ns, ready_ns + max_hold_ns);
        // The pacer itself must never stretch a present interval past one period: when the
        // frame-start lookup lands one pipeline stage late (present_id resolved to the next sim
        // frame) or the game thread hitched, `sim_start + lead` overshoots and used to hold the
        // frame a full extra budget (`pace = period - headroom`, dt = 2x period).
        if (has_last_shown_) {
            desired_ns = std::min(desired_ns, std::max(ready_ns, last_shown_ns_ + period_ns));
        }
        desired_ns = std::max(ready_ns, desired_ns);
        return desired_ns;
    }

    /// Records the actual monotonic time at which the paced slot completed (post-sleep in FullCap,
    /// or post-AcquireNextImage when VBlank/swapchain stalled or in FifoAtRefresh).
    void NoteShown(std::uint64_t shown_ns) noexcept {
        last_shown_ns_ = has_last_shown_ ? std::max(last_shown_ns_, shown_ns) : shown_ns;
        has_last_shown_ = true;
    }

    std::uint64_t CurrentLeadNs() const noexcept {
        return lead_ns_;
    }

private:
    std::array<std::uint64_t, kWindow> samples_{};
    std::size_t count_ = 0;
    std::size_t next_ = 0;
    std::uint64_t lead_ns_ = 0;
    bool has_lead_ = false;
    std::uint64_t last_shown_ns_ = 0;
    bool has_last_shown_ = false;
    std::uint64_t vblank_slot_ns_ = 0;
    bool has_vblank_slot_ = false;
    Mode last_mode_ = Mode::Off;
    std::uint64_t last_period_ns_ = 0;
};

} // namespace Vulkan::PresentPacing

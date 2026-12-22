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
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Vulkan::PresentPacing {

enum class Mode : std::uint8_t {
    Off = 0,
    FullCap = 1,
    FifoAtRefresh = 2,
};

struct Selection {
    Mode mode = Mode::Off;
    std::uint64_t period_ns = 0;
    /// True on non-FIFO swapchains (Mailbox/Immediate) when the active FPS cap matches the display
    /// refresh rate within +/-2% (e.g. 170@170 Hz, 144@144 Hz, 120@120 Hz). Keeps zero-backlog
    /// recovery strictly >= period_ns so post-spike catch-up and lead decay never crawl above
    /// refresh rate into multi-frame Mailbox VBlank drop chatter.
    bool cap_at_refresh = false;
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
        if (target_period_ns == 0ull) {
            return {Mode::Off, 0ull, false};
        }
        const std::uint64_t vblank_ns =
            (display_hz > 0) ? (1'000'000'000ull / static_cast<std::uint64_t>(display_hz)) : 0ull;
        const std::uint64_t diff_ns =
            (vblank_ns > 0ull)
                ? (target_period_ns > vblank_ns ? target_period_ns - vblank_ns
                                                : vblank_ns - target_period_ns)
                : ~0ull;
        const bool at_refresh = (vblank_ns > 0ull) && (diff_ns <= (vblank_ns / 50ull));
        return {Mode::FullCap, target_period_ns, at_refresh};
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
        vblank_q2_streak_ = 0;
        vblank_drain_cooldown_ = 0;
        nudge_frames_left_ = 0;
        nudge_step_ns_ = 0;
        last_mode_ = Mode::Off;
        last_period_ns_ = 0;
    }

    /// Arms a smooth multi-frame phase shift (+`step_ns` per frame for `frames` frames) used on
    /// `cap_at_refresh` Mailbox/Immediate swapchains to step off a hardware VBlank cliff into the
    /// center of the safe scanout window without creating a frame-time spike.
    void TriggerPhaseNudge(std::uint32_t frames, std::uint64_t step_ns) noexcept {
        if (frames == 0u || step_ns == 0ull) {
            return;
        }
        nudge_frames_left_ = frames;
        nudge_step_ns_ = step_ns;
    }

    void ClearPhaseNudge() noexcept {
        nudge_frames_left_ = 0;
        nudge_step_ns_ = 0;
    }

    std::uint32_t PhaseNudgeFramesLeft() const noexcept {
        return nudge_frames_left_;
    }

    /// Computes the earliest monotonic timestamp (ns) at which the ready frame should proceed to
    /// swapchain present. Always returns >= `ready_ns`.
    std::uint64_t ComputeTarget(std::uint64_t sim_start_ns, std::uint64_t ready_ns, Mode mode,
                                std::uint64_t period_ns, std::uint32_t queued_before,
                                const VblankAnchor* vblank = nullptr,
                                bool cap_at_refresh = false) noexcept {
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

            // Steady-state rigid grid: advance by k refreshes. Drain by 1 refresh (k - 1) ONLY:
            //   1) immediately on runaway backlog (queued_before >= 3), OR
            //   2) once with hysteresis (8 consecutive frames at queued_before >= 2, then 24-frame
            //      cooldown) so a queue parked at depth 2 after a cap switch or loading screen
            //      settles smoothly to depth 1 (~16.7 ms lower input lag and more blit headroom
            //      before draw[N+1] while preserving 1 frame of GPU clock-drop cushion and zero
            //      14.5 <-> 18.7 ms ping-pong).
            if (vblank_drain_cooldown_ > 0u) {
                --vblank_drain_cooldown_;
            }
            if (queued_before >= 2u) {
                if (vblank_q2_streak_ < 100u) {
                    ++vblank_q2_streak_;
                }
            } else {
                vblank_q2_streak_ = 0u;
            }
            const bool drain_runaway = (queued_before >= 3u && vblank_divisor >= 2.0);
            const bool drain_parked_q2 = (queued_before >= 2u && vblank_divisor >= 2.0 &&
                                          vblank_q2_streak_ >= 8u && vblank_drain_cooldown_ == 0u);
            double step_refreshes = vblank_divisor;
            if (drain_runaway || drain_parked_q2) {
                step_refreshes = vblank_divisor - 1.0;
                if (drain_parked_q2) {
                    vblank_q2_streak_ = 0u;
                    vblank_drain_cooldown_ = 24u;
                }
            }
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
        vblank_q2_streak_ = 0;
        vblank_drain_cooldown_ = 0;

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

        std::uint64_t nudge_ns = 0ull;
        if (cap_at_refresh && queued_before == 0u && nudge_frames_left_ > 0u && nudge_step_ns_ > 0ull) {
            nudge_ns = std::min<std::uint64_t>(nudge_step_ns_, period_ns / 6ull);
            --nudge_frames_left_;
            if (nudge_frames_left_ == 0u) {
                nudge_step_ns_ = 0ull;
            }
        } else if (!cap_at_refresh || queued_before >= 2u) {
            nudge_frames_left_ = 0u;
            nudge_step_ns_ = 0ull;
        }

        std::uint64_t spaced_ns = ready_ns;
        if (has_last_shown_) {
            // When cap_at_refresh is active (Mailbox/Immediate capped at display Hz, e.g. 170@170
            // or 240@240 Hz), NEVER pace faster than one full display refresh (period_ns) — even
            // when a queued backlog exists (queued_before >= 1): presenting 2 frames inside a single
            // VBlank on Mailbox guarantees a dropped frame and starves Windows DXGI AcquireNextImage
            // into a locked 2-frame ping-pong oscillator (2.5 ms <-> 11.5 ms, 7% <2ms).
            // When capped strictly below display Hz (!cap_at_refresh), keep gentle -0.78% recovery
            // at Q==0 and faster backlog draining at Q>=1.
            std::uint64_t min_step_ns =
                cap_at_refresh ? (period_ns + nudge_ns) : (period_ns - (period_ns / 128ull));
            if (!cap_at_refresh) {
                if (queued_before >= 2u) {
                    min_step_ns = period_ns - (period_ns / 8ull);
                } else if (queued_before == 1u) {
                    min_step_ns =
                        (sim_start_ns == 0ull) ? (period_ns - (period_ns / 20ull))
                                               : (period_ns - (period_ns / 32ull));
                }
            }
            spaced_ns = last_shown_ns_ + min_step_ns;
        }

        std::uint64_t desired_ns = ready_ns;
        if (sim_start_ns != 0ull && queued_before < 2u) {
            desired_ns = std::max(from_start_ns, spaced_ns);
        } else if (has_last_shown_) {
            desired_ns = spaced_ns;
        }

        // On cap_at_refresh, always allow holding up to exact period_ns + nudge_ns (never clipping
        // down to budget_ns/2 = 1.95 ms at 240 Hz!) so Mailbox never emits sub-VBlank burst frames.
        const std::uint64_t hold_base_ns = cap_at_refresh ? period_ns : budget_ns;
        const std::uint64_t max_hold_ns =
            (!cap_at_refresh && queued_before >= 2u)
                ? (budget_ns / 2ull)
                : std::min<std::uint64_t>(hold_base_ns + nudge_ns, kMaxSingleHoldNs);
        desired_ns = std::min(desired_ns, ready_ns + max_hold_ns);
        // The pacer itself must never stretch a present interval past one period (plus any active
        // VBlank-cliff phase nudge step): when the frame-start lookup lands one pipeline stage late
        // (present_id resolved to the next sim frame) or the game thread hitched, `sim_start + lead`
        // overshoots and used to hold the frame a full extra budget (`pace = period - headroom`).
        if (has_last_shown_) {
            desired_ns =
                std::min(desired_ns, std::max(ready_ns, last_shown_ns_ + period_ns + nudge_ns));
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
    std::uint32_t vblank_q2_streak_ = 0;
    std::uint32_t vblank_drain_cooldown_ = 0;
    std::uint32_t nudge_frames_left_ = 0;
    std::uint64_t nudge_step_ns_ = 0;
    Mode last_mode_ = Mode::Off;
    std::uint64_t last_period_ns_ = 0;
};

/// Pure, zero-Vulkan detector for Mailbox/Immediate `cap_at_refresh` VBlank-cliff crossings using
/// hardware scanout timestamps (`VK_EXT_present_timing`).
///
/// When a random CPU/GPU spike shifts `vkQueuePresentKHR`'s absolute phase onto the monitor's
/// VBlank edge (e.g. 170.000 Hz cap on a 170.010 Hz panel), crystal drift is only ~0.34 us/frame,
/// Detecting either:
///   - a dropped Mailbox frame (`display_ns == 0` or skipped `present_id`, confirmed when the next
///     valid hardware scanout `display_ns > 0` arrives with `present_id > last_disp_pid_ + 1`)
///     while recent presents were steady (`0.85..1.20x period`), OR
///   - a double-refresh scanout (`dc > 1.50x period`) while BOTH `pid` and `pid - 1` had steady
///     presents (`<= 1.20x period`, filtering out real CPU/GPU spikes),
/// triggers a single smooth +0.50*period phase shift (6 frames x +period/12) into the center of
/// the safe VBlank window, with strict `present_id` + frame cooldown to make oscillation impossible.
/// Composited surfaces (e.g. Borderless Windowed on Wayland) that report `display_ns == 0` for
/// every frame never produce a false-positive drop because valid scanout timestamps are required
/// before and after the gap.
class MailboxCliffDetector {
public:
    static constexpr std::uint32_t kNudgeFrames = 6u;
    static constexpr std::uint64_t kNudgeStepDivisor = 12ull; // 6 * (period / 12) = +0.50 * period
    static constexpr std::uint64_t kPostNudgeMarginPids = 8ull;
    static constexpr std::uint32_t kMinCooldownFrames = 30u;

    enum class Reason : std::uint8_t {
        None = 0,
        MailboxDrop = 1,
        SteadyDoubleRefresh = 2,
    };

    void Reset() noexcept {
        for (auto& e : ring_) {
            e = Entry{};
        }
        ring_next_ = 0;
        last_submitted_pid_ = 0;
        last_disp_pid_ = 0;
        last_disp_ns_ = 0;
        cooldown_until_pid_ = 0;
        cooldown_frames_left_ = 0;
    }

    void NotePresented(std::uint64_t present_id, std::uint64_t pres_dt_ns) noexcept {
        if (present_id == 0ull) {
            return;
        }
        if (last_submitted_pid_ != 0ull && present_id <= last_submitted_pid_) {
            // Swapchain recreated (present_id restarted from 1).
            Reset();
        }
        last_submitted_pid_ = present_id;
        if (cooldown_frames_left_ > 0u) {
            --cooldown_frames_left_;
        }
        ring_[ring_next_] = Entry{present_id, pres_dt_ns};
        ring_next_ = (ring_next_ + 1u) % kRingSize;
    }

    Reason ConsumeTimingSample(std::uint64_t present_id, std::uint64_t display_ns,
                               std::uint64_t period_ns) noexcept {
        if (present_id == 0ull || period_ns == 0ull) {
            return Reason::None;
        }
        const bool in_cooldown =
            (cooldown_frames_left_ > 0u) || (present_id <= cooldown_until_pid_);

        auto is_steady = [&](std::uint64_t pid) noexcept -> bool {
            const std::uint64_t dt = LookupDt(pid);
            if (dt == 0ull) {
                return false;
            }
            const std::uint64_t lo = (period_ns * 85ull) / 100ull;
            const std::uint64_t hi = (period_ns * 120ull) / 100ull;
            return dt >= lo && dt <= hi;
        };

        auto arm_cooldown = [&]() noexcept {
            const std::uint64_t base_pid = std::max(last_submitted_pid_, present_id);
            cooldown_until_pid_ = base_pid + kNudgeFrames + kPostNudgeMarginPids;
            cooldown_frames_left_ = kMinCooldownFrames;
        };

        // Ignore records without a hardware scanout timestamp (`display_ns == 0`):
        // - On composited/Borderless surfaces (e.g. NVIDIA Wayland `stages=0x5` without direct
        //   scanout), the driver reports `QUEUE_OPERATIONS_END` with `first_pixel_* == 0` on
        //   every frame; treating `display_ns == 0` alone as a Mailbox drop fired a bogus +2.94 ms
        //   phase nudge every 30 frames (locking 170 Hz cap down to ~166-167 FPS with 0.20 ms jitter).
        // - For a genuine isolated Mailbox overwrite during direct scanout, leaving `last_disp_pid_`
        //   unchanged causes Case 1b below to detect the exact `present_id` gap as soon as the
        //   immediately following displayed frame (`display_ns > 0`) arrives 1 frame later.
        if (display_ns == 0ull) {
            return Reason::None;
        }

        // Displayed frame with a valid hardware scanout timestamp.
        Reason triggered = Reason::None;
        if (last_disp_pid_ != 0ull && present_id > last_disp_pid_) {
            // Case 1b: One or more tracked presents between last_disp_pid_ and present_id were
            // dropped/omitted by Mailbox while pacing was steady.
            if (!in_cooldown && present_id > last_disp_pid_ + 1ull &&
                present_id - last_disp_pid_ <= 4ull) {
                bool all_steady = is_steady(last_disp_pid_) && is_steady(present_id);
                for (std::uint64_t mid = last_disp_pid_ + 1ull; all_steady && mid < present_id;
                     ++mid) {
                    if (!is_steady(mid)) {
                        all_steady = false;
                    }
                }
                if (all_steady) {
                    triggered = Reason::MailboxDrop;
                }
            }

            // Case 2: Consecutive displayed frames spanned >= 1.5x refresh while both presents
            // (current and previous) were steady on-time frames (excludes real CPU/GPU spikes).
            if (triggered == Reason::None && !in_cooldown && present_id == last_disp_pid_ + 1ull &&
                display_ns > last_disp_ns_) {
                const std::uint64_t dc_ns = display_ns - last_disp_ns_;
                const std::uint64_t dbl_lo = (period_ns * 150ull) / 100ull;
                const std::uint64_t dbl_hi = period_ns * 4ull;
                if (dc_ns >= dbl_lo && dc_ns <= dbl_hi && is_steady(present_id) &&
                    is_steady(present_id - 1ull)) {
                    triggered = Reason::SteadyDoubleRefresh;
                }
            }
        }

        if (present_id >= last_disp_pid_) {
            last_disp_pid_ = present_id;
            last_disp_ns_ = display_ns;
        }
        if (triggered != Reason::None) {
            arm_cooldown();
        }
        return triggered;
    }

private:
    struct Entry {
        std::uint64_t pid = 0;
        std::uint64_t pres_dt_ns = 0;
    };

    static constexpr std::size_t kRingSize = 32;

    std::uint64_t LookupDt(std::uint64_t pid) const noexcept {
        if (pid == 0ull) {
            return 0ull;
        }
        for (const auto& e : ring_) {
            if (e.pid == pid) {
                return e.pres_dt_ns;
            }
        }
        return 0ull;
    }

    std::array<Entry, kRingSize> ring_{};
    std::size_t ring_next_ = 0;
    std::uint64_t last_submitted_pid_ = 0;
    std::uint64_t last_disp_pid_ = 0;
    std::uint64_t last_disp_ns_ = 0;
    std::uint64_t cooldown_until_pid_ = 0;
    std::uint32_t cooldown_frames_left_ = 0;
};

/// Pure decision helper: returns true when NVIDIA Reflex vkLatencySleepNV should be skipped
/// because the GPU has already finished the latest submitted render frame and no unpresented
/// frames are queued (prevents CPU-bound / parity oversleep bubbles and frametime sawtoothing).
[[nodiscard]] constexpr bool ShouldSkipNvSleepForIdleGpu(bool gpu_wake_enabled, bool fg_active,
                                                         std::uint32_t queued_presents,
                                                         bool has_latest_gpu_work,
                                                         std::uint64_t completed_gpu_tick,
                                                         std::uint64_t latest_gpu_tick) noexcept {
    if (!gpu_wake_enabled || fg_active || queued_presents > 0u || !has_latest_gpu_work ||
        latest_gpu_tick == 0ull) {
        return false;
    }
    return completed_gpu_tick >= latest_gpu_tick;
}

/// Pure validation helper for VK_NV_low_latency2 frame reports: rejects incomplete, stale, or
/// non-monotonic stage timestamps (including corrupted NGX/DLSS gpuRenderEndTimeUs outliers)
/// and computes valid end-to-end PC latency.
[[nodiscard]] constexpr bool ValidateNvLatencyReport(std::uint64_t sim_start_us,
                                                     std::uint64_t input_sample_us,
                                                     std::uint64_t render_submit_start_us,
                                                     std::uint64_t gpu_render_end_us,
                                                     std::uint64_t present_end_us,
                                                     std::uint64_t& out_pc_latency_us) noexcept {
    const std::uint64_t start_us = sim_start_us != 0ull ? sim_start_us : input_sample_us;
    if (start_us == 0ull) {
        return false;
    }
    // Under NGX DLSS multi-submit frames, NVIDIA drivers can occasionally report a stale or
    // mismatched gpuRenderEndTimeUs > 60 ms past presentEndTimeUs (130-240 ms HUD artifact).
    // Prefer gpuRenderEndTimeUs when plausible, otherwise fall back cleanly to presentEndTimeUs.
    std::uint64_t end_us = 0ull;
    if (gpu_render_end_us != 0ull && present_end_us != 0ull) {
        end_us = (gpu_render_end_us <= present_end_us + 60'000ull) ? gpu_render_end_us
                                                                   : present_end_us;
    } else {
        end_us = gpu_render_end_us != 0ull ? gpu_render_end_us : present_end_us;
    }
    if (end_us <= start_us) {
        return false;
    }
    if (render_submit_start_us != 0ull &&
        (render_submit_start_us < start_us || end_us < render_submit_start_us)) {
        return false;
    }
    const std::uint64_t delta_us = end_us - start_us;
    if (delta_us >= 250'000ull) {
        return false;
    }
    out_pc_latency_us = delta_us;
    return true;
}

/// Gates Mailbox `cap_at_refresh` VBlank-cliff hardware timing (`VK_EXT_present_timing`) so it
/// only activates when the game is genuinely paced near the monitor refresh cap (`queued == 0`
/// and either actively sleeping in PresentPacer or delivering frames within 1.25x of `period_ns`).
/// Avoids 24/7 per-frame present-timing queries while GPU-bound well below refresh (e.g. 130 FPS
/// on a 240 Hz monitor).
class CliffWatchGate {
public:
    static constexpr std::uint32_t kArmFrames = 8u;
    static constexpr std::uint32_t kDisarmMisses = 8u;

    void Reset() noexcept {
        near_cap_streak_ = 0;
        miss_streak_ = 0;
        active_ = false;
    }

    bool Update(bool eligible, std::uint32_t queued_before, std::uint64_t pace_ns,
                std::uint64_t frame_dt_ns, std::uint64_t period_ns) noexcept {
        if (!eligible || period_ns == 0ull) {
            Reset();
            return false;
        }
        const std::uint64_t near_hi = (period_ns * 125ull) / 100ull;
        const bool near_cap =
            (queued_before == 0u) &&
            (pace_ns > 0ull || (frame_dt_ns > 0ull && frame_dt_ns <= near_hi));
        if (near_cap) {
            miss_streak_ = 0;
            if (near_cap_streak_ < kArmFrames) {
                ++near_cap_streak_;
            }
            if (near_cap_streak_ >= kArmFrames) {
                active_ = true;
            }
        } else {
            near_cap_streak_ = 0;
            if (active_) {
                ++miss_streak_;
                if (miss_streak_ >= kDisarmMisses) {
                    active_ = false;
                    miss_streak_ = 0;
                }
            }
        }
        return active_;
    }

    [[nodiscard]] bool Active() const noexcept {
        return active_;
    }

private:
    std::uint32_t near_cap_streak_ = 0;
    std::uint32_t miss_streak_ = 0;
    bool active_ = false;
};

/// Leaky-bucket stall watchdog for `vkGetPastPresentationTimingEXT()`.
/// Truly non-blocking drivers return in 5-50 us; drivers that serialize against DXGI/GPU
/// completion stall 5-12 ms per call, backing up all present frames (`q = 5`) and inflating
/// Reflex PC latency to ~50 ms. Trips permanently for the session after sustained >=1.5 ms
/// stalls while ignoring isolated one-off OS preemptions.
class PresentTimingStallGuard {
public:
    static constexpr std::uint64_t kStallThresholdNs = 1'500'000ull;       // 1.5 ms
    static constexpr std::uint64_t kSevereStallThresholdNs = 4'000'000ull; // 4.0 ms
    static constexpr std::uint64_t kFastCallNs = 500'000ull;               // 0.5 ms
    static constexpr std::uint32_t kTripStrikes = 6u;

    void Reset() noexcept {
        strikes_ = 0;
        tripped_ = false;
    }

    /// Records the measured wall-clock duration of one `vkGetPastPresentationTimingEXT` call.
    /// Returns true strictly on the call that newly trips the guard.
    bool RecordCall(std::uint64_t duration_ns) noexcept {
        if (tripped_) {
            return false;
        }
        if (duration_ns >= kSevereStallThresholdNs) {
            strikes_ += 3u;
        } else if (duration_ns >= kStallThresholdNs) {
            strikes_ += 2u;
        } else if (duration_ns <= kFastCallNs && strikes_ > 0u) {
            --strikes_;
        }
        if (strikes_ >= kTripStrikes) {
            tripped_ = true;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool Tripped() const noexcept {
        return tripped_;
    }
    [[nodiscard]] std::uint32_t Strikes() const noexcept {
        return strikes_;
    }

private:
    std::uint32_t strikes_ = 0;
    bool tripped_ = false;
};

/// Computes the Presenter intermediate Frame pool size (`Presenter::frames`).
///
/// Bounding the pool to `frames_ahead + 1` (default `2` for `BB_FRAMES_AHEAD=1`: 1 frame actively
/// inside `bb:Present` plus at most 1 queued ahead on GPU) structurally keeps `QueuedPresents <= 1`.
/// Previously allocating `max(swapchain_images + 2, 5)` (= 6 frames on 4-image Windows Mailbox)
/// allowed a single post-load hitch to fill 5 already-rendered frames into `Display::present_work`
/// (`q = 5`), adding ~35-40 ms of dead queue latency (`Reflex PC = 56.9 ms`, stalling CPU 1 in
/// `GnmWait` so Reflex slept 0 ms) and feeding a self-sustaining `4.18 <-> 12.8 ms` DXGI
/// `vkAcquireNextImageKHR` period-2 sawtooth with GPU `InterWait` bubbles on GPU-bound high-refresh
/// displays (e.g. 120 FPS under 240 Hz Cap).
///
/// When `frames_ahead == 0` (explicit unbounded benchmark mode), preserves `max(swapchain + 2, 5)`.
/// Under Windows AMD `uncapped_gpu_wait` (`post_khr` gating), Frame N waits inside `bb:Present`
/// for GPU blit completion + `vkQueuePresentKHR` while Frame N+1 sits ready in `present_work`.
/// Allocating 3 intermediate slots (`frames_ahead + 2`) prevents Stage B from stalling inside
/// `GetRenderFrame()` while keeping capped latency bounded by `DeferFrameWait(frames_ahead)`.
/// Explicit `env_override > 0` (`BB_PRESENT_FRAMES`) overrides the pool size (clamped to [2, 8]).
inline constexpr std::uint32_t ComputePresenterFrameCount(std::uint32_t swapchain_images,
                                                          std::uint32_t frames_ahead,
                                                          int env_override,
                                                          bool uncapped_gpu_wait = false) noexcept {
    if (env_override > 0) {
        return static_cast<std::uint32_t>(std::clamp(env_override, 2, 8));
    }
    if (frames_ahead > 0u) {
        const std::uint32_t extra = uncapped_gpu_wait ? 2u : 1u;
        return std::clamp<std::uint32_t>(frames_ahead + extra, 2u, 8u);
    }
    return std::max<std::uint32_t>(swapchain_images + 2u, 5u);
}

/// Policy helper for `BB_PRESENT_STRICT_ORDER`: defaults to ON on all GPUs because
/// `present_scheduler` submits its tiny (0.03-0.07 ms) present blit onto graphics queue 0 right
/// behind `Draw(N)`, eliminating both shared-queue inversions (NVIDIA `fam0(shared-gfx)`) and
/// single-GFX-pipe cross-queue WDDM preemption/starvation (AMD RDNA / Intel Arc `fam0 q0` vs `q1`),
/// while `vkQueuePresentKHR` continues to run on dedicated `fam0 q1` (`own-gfx-q1`) when available.
[[nodiscard]] inline bool ShouldUseStrictBlitOrder(const char* env_override) noexcept {
    if (env_override && env_override[0] != '\0') {
        return env_override[0] != '0';
    }
    return true;
}

/// Decides whether Frame N should arm `SharedQueueBlitOrderGate` (`Draw(N) -> Blit(N) -> Draw(N+1)`).
///
/// Active on every unlocked gameplay frame (capped, VSync FIFO, Frame Generation, and uncapped
/// Immediate/Mailbox on all GPUs) so `Draw(N+1)` can never overtake `Blit(N)` on shared graphics
/// queue 0 (`fam0 q0`). On Windows AMD uncapped Immediate/Mailbox (`uncapped_gpu_wait && !is_fifo
/// && target_period_ns == 0 && !fg_active`), `Scheduler::SubmitAsync` offloads any gated
/// `vkQueueSubmit` to its non-blocking `bb:VkSubmit` worker so `bb:VkRecorder` keeps recording all
/// submissions of Frame `N+1` in parallel with zero stall while `bb:Present` finishes `Blit(N)`
/// and `vkQueuePresentKHR(N)`.
[[nodiscard]] inline constexpr bool ShouldGateBlitOrderForFrame(bool strict_present_order,
                                                                bool loading_burst,
                                                                bool clean_pacer, bool unlocked,
                                                                bool is_fifo,
                                                                std::uint64_t target_period_ns,
                                                                bool fg_active,
                                                                bool uncapped_gpu_wait) noexcept {
    (void)is_fifo;
    (void)target_period_ns;
    (void)fg_active;
    (void)uncapped_gpu_wait;
    if (!strict_present_order || loading_burst || !clean_pacer || !unlocked) {
        return false;
    }
    return true;
}

/// When `bb:Present` releases `SharedQueueBlitOrderGate` so `Draw(N+1)` may submit onto `fam0 q0`.
enum class BlitGateRelease : std::uint8_t {
    /// Release immediately after `present_scheduler.Flush(Blit N)`.
    AfterFlush = 0,
    /// Hold until `present_scheduler.Wait(pres_tick)` confirms `Blit(N)` finished on the GPU, then
    /// release (and let `bb:VkSubmit` dispatch `Draw(N+1)`) BEFORE `PresentPacer` / `vkQueuePresentKHR`.
    /// Eliminates Windows NVIDIA shared-gfx WDDM fence-interrupt coalescing between `Blit(N)` and
    /// `Draw(N+1)_Subm1` (`+18% <2ms`) while overlapping `Draw(N+1)` with `vkQueuePresentKHR`
    /// (~0.5 ms) so GPU throughput stays unthrottled.
    AfterGpuWait = 1,
    /// Hold through `Wait(pres_tick)` AND `vkQueuePresentKHR(N)` (Windows AMD proprietary uncapped
    /// non-FIFO, non-FG anti-sawtooth path, or explicit `BB_PRESENT_GATE_POST_KHR=1`).
    AfterPresent = 2,
};

/// Selects when Frame N releases `SharedQueueBlitOrderGate`.
/// `env_override` (`BB_PRESENT_GATE_POST_KHR`): `< 0` = auto, `0` = AfterFlush, `1` = AfterPresent,
/// `2` = AfterGpuWait (falls back to AfterPresent if no GPU wait occurs).
[[nodiscard]] inline constexpr BlitGateRelease SelectBlitGateRelease(
    bool has_blit_seq, bool is_fifo, bool pres_paced, bool fg_active, bool uncapped_gpu_wait,
    bool win32_nvidia_shared_gfx, bool will_wait_blit_done, int env_override = -1) noexcept {
    if (!has_blit_seq) {
        return BlitGateRelease::AfterFlush;
    }
    if (env_override >= 0) {
        if (env_override == 0) {
            return BlitGateRelease::AfterFlush;
        }
        if (env_override == 2) {
            return will_wait_blit_done ? BlitGateRelease::AfterGpuWait
                                       : BlitGateRelease::AfterPresent;
        }
        return BlitGateRelease::AfterPresent;
    }
    if (uncapped_gpu_wait && !is_fifo && !pres_paced && !fg_active) {
        return BlitGateRelease::AfterPresent;
    }
    if (win32_nvidia_shared_gfx && !is_fifo && !fg_active && will_wait_blit_done) {
        return BlitGateRelease::AfterGpuWait;
    }
    return BlitGateRelease::AfterFlush;
}

/// Legacy boolean wrapper kept for existing callers/tests: true iff gate stays held past Present.
[[nodiscard]] inline constexpr bool ShouldReleaseBlitGateAfterPresent(
    bool has_blit_seq, bool is_fifo, bool pres_paced, bool fg_active, bool uncapped_gpu_wait,
    int env_override = -1) noexcept {
    return SelectBlitGateRelease(has_blit_seq, is_fifo, pres_paced, fg_active, uncapped_gpu_wait,
                                 /*win32_nvidia_shared_gfx=*/false, /*will_wait_blit_done=*/false,
                                 env_override) == BlitGateRelease::AfterPresent;
}

/// Strict `Draw(N) -> Blit(N) -> Draw(N+1) -> Blit(N+1)` queue-ordering gate for `present_scheduler`
/// blits sharing graphics queue 0 (`fam0 q0`) with `draw_scheduler`.
///
/// Without this gate (or when `Blit(N)` is submitted onto a second graphics queue `fam0 q1` sharing
/// the same physical GFX engine on AMD/Intel Windows WDDM), while `bb:Present` finishes
/// `vkQueuePresentKHR(N-1)` + `AcquireNextImage` + `RecordPresent(N)` (~0.4-0.5 ms), `Stage B` +
/// `bb:DrawRec` submit `Draw(N+1)` onto `fam0 q0` AHEAD of `Blit(N)` (0.03-0.07 ms). The GPU then
/// runs `[Draw(N) -> Draw(N+1) -> Blit(N)]` (or preempts/starves `q1` behind `q0` for 2-14+ ms),
/// creating alternating early/late sawtooth frames (`3.3 <-> 8.5 ms` on RX 9070 XT or `4.17 / 4.17 /
/// 11.5 ms` DXGI stalls on NVIDIA) despite flat `GpuBusy`.
///
/// Proof of zero deadlock:
///   - Frame `N`'s own draw batches capture `required_seq <= N - 1` BEFORE `PrepareFrame(N)`
///     advances `required_seq = N` (after `draw_scheduler.Flush()`).
///   - `bb:Present` for Frame `N` waits only on `draw_scheduler.WaitSubmitted(F_N.ready_tick)`
///     (which belongs strictly to `seq <= N - 1`, never blocked by `seq == N`), submits `Blit(N)`
///     on `fam0 q0`, and immediately notifies `completed_seq = N` (with `ReleaseFrame` and
///     `Disable()` as safety nets for skipped frames and shutdown).
///   - `Stage B` never blocks on this gate; only `bb:DrawRec` waits right before `vkQueueSubmit`
///     of `F_{N+1}`'s first batch, leaving `~5+ ms` of GPU overlap headroom on `F_N` (0 ms bubble)
///     and completely absorbing transient `AcquireNextImage` jitter inside `F_N`'s GPU render time.
///   - On GPUs with a dedicated present graphics queue (`fam0 q1`), `vkQueuePresentKHR` STILL runs
///     on `fam0 q1` (zero `submit_mutex` contention and zero waiting behind `Draw(N+1)` during
///     capped `PresentPacer` sleep), while `Blit(N)` executes on `fam0 q0` in hardware FIFO order.
class SharedQueueBlitOrderGate {
public:
    static constexpr std::uint32_t kDefaultTimeoutMs = 20u;

    void Reset() noexcept {
        required_seq_.store(0, std::memory_order_relaxed);
        completed_seq_.store(0, std::memory_order_relaxed);
        disabled_.store(false, std::memory_order_relaxed);
    }

    /// Producer thread (Stage B): advances the blit sequence that subsequent draw batches must
    /// wait for before submitting onto the shared graphics queue. Call strictly AFTER flushing
    /// Frame N's final submission so Frame N itself captures `<= N - 1`.
    void SetRequiredSeq(std::uint64_t seq) noexcept {
        std::uint64_t prev = required_seq_.load(std::memory_order_relaxed);
        while (seq > prev && !required_seq_.compare_exchange_weak(
                                 prev, seq, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    [[nodiscard]] std::uint64_t RequiredSeq() const noexcept {
        return required_seq_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t CompletedSeq() const noexcept {
        return completed_seq_.load(std::memory_order_acquire);
    }

    /// Present thread (`bb:Present`): called immediately after `present_scheduler.Flush()` submits
    /// Frame N's blit onto the shared queue (and in `ReleaseFrame` when a frame is skipped).
    void NotifyBlitSubmitted(std::uint64_t seq) noexcept {
        if (seq == 0ull) {
            return;
        }
        std::uint64_t prev = completed_seq_.load(std::memory_order_relaxed);
        while (seq > prev && !completed_seq_.compare_exchange_weak(
                                 prev, seq, std::memory_order_release, std::memory_order_relaxed)) {
        }
        if (seq > prev) {
            // Pair seq_cst fence with WaitUntilSubmitted's waiters_.fetch_add(1, seq_cst) so we
            // skip locking mutex_ + cv_.notify_all() on every frame when nobody is blocked.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (waiters_.load(std::memory_order_relaxed) != 0u) [[unlikely]] {
                std::scoped_lock lk{mutex_};
                cv_.notify_all();
            }
        }
    }

    /// Teardown hook (called at the very top of `Presenter::~Presenter` before `Finish()`).
    void Disable() noexcept {
        disabled_.store(true, std::memory_order_release);
        std::scoped_lock lk{mutex_};
        cv_.notify_all();
    }

    /// Fast lock-free check used by `Scheduler::SubmitAsync` to decide whether `bb:VkRecorder` can
    /// submit inline with zero wakeup or should hand the pre-recorded batch off to `bb:VkSubmit`
    /// so command recording of subsequent batches never blocks on the gate.
    [[nodiscard]] bool IsSatisfied(std::uint64_t req_seq, bool bypass = false) const noexcept {
        return req_seq == 0ull || bypass ||
               completed_seq_.load(std::memory_order_acquire) >= req_seq ||
               disabled_.load(std::memory_order_acquire);
    }

    /// Recording/submit thread (`bb:DrawRec` / `bb:VkSubmit`): waits outside `submit_mutex` until
    /// Frame `req_seq`'s present blit (or `vkQueuePresentKHR` under post-KHR release) has finished.
    /// Returns true if satisfied cleanly, false if released by the safety timeout.
    bool WaitUntilSubmitted(std::uint64_t req_seq, bool bypass = false,
                            std::uint32_t timeout_ms = kDefaultTimeoutMs) noexcept {
        if (IsSatisfied(req_seq, bypass)) {
            return true;
        }
        waiters_.fetch_add(1u, std::memory_order_seq_cst);
        bool ok = false;
        if (IsSatisfied(req_seq, bypass)) {
            ok = true;
        } else {
            std::unique_lock lk{mutex_};
            ok = cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
                return completed_seq_.load(std::memory_order_acquire) >= req_seq ||
                       disabled_.load(std::memory_order_acquire);
            });
        }
        waiters_.fetch_sub(1u, std::memory_order_release);
        return ok;
    }

private:
    std::atomic<std::uint64_t> required_seq_{0};
    std::atomic<std::uint64_t> completed_seq_{0};
    std::atomic<bool> disabled_{false};
    alignas(64) std::atomic<std::uint32_t> waiters_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
};

/// D3 (M2-3): Steam Deck Game Mode (`gamescope` / `VK_GOOGLE_display_timing`) refresh-period
/// fitter and exact slot scheduler. On a 90 Hz / 60 Hz gamescope panel where SDL reports a
/// slightly skewed mode (e.g. 89.89 Hz), fits the true panel period over the last 600 actual
/// scanout intervals and computes exact `desiredPresentTime` slots for integer divisors (2, 3, 4:
/// e.g. 30 or 45 FPS on 90 Hz, 30 FPS on 60 Hz), eliminating 4-2-4-2 cadence drift.
class GoogleDisplayLock {
public:
    static constexpr std::size_t kWindow = 600u;
    static constexpr std::size_t kMinSamples = 90u;

    void Reset(std::uint64_t cycle_ns) noexcept {
        cycle_ns_ = cycle_ns;
        last_shown_ns_ = 0;
        last_slot_ns_ = 0;
        count_ = 0;
        cursor_ = 0;
        sum_ns_ = 0;
        sum_k_ = 0;
    }

    void NoteActualPresent(std::uint64_t actual_ns) noexcept {
        if (cycle_ns_ == 0ull || actual_ns == 0ull) {
            return;
        }
        if (last_shown_ns_ != 0ull && actual_ns > last_shown_ns_) {
            const std::uint64_t dt = actual_ns - last_shown_ns_;
            const std::uint64_t k = (dt + cycle_ns_ / 2ull) / cycle_ns_;
            const std::int64_t err =
                static_cast<std::int64_t>(dt) - static_cast<std::int64_t>(k * cycle_ns_);
            if (k >= 1ull && k <= 8ull && std::llabs(err) <= 1'000'000ll) {
                if (count_ == kWindow) {
                    sum_ns_ -= ring_dt_[cursor_];
                    sum_k_ -= ring_k_[cursor_];
                } else {
                    ++count_;
                }
                ring_dt_[cursor_] = dt;
                ring_k_[cursor_] = k;
                sum_ns_ += dt;
                sum_k_ += k;
                cursor_ = (cursor_ + 1u) % kWindow;
            }
        }
        if (actual_ns > last_shown_ns_) {
            last_shown_ns_ = actual_ns;
        }
    }

    [[nodiscard]] std::uint64_t FittedPeriodNs() const noexcept {
        if (cycle_ns_ == 0ull || count_ < kMinSamples || sum_k_ == 0ull) {
            return cycle_ns_;
        }
        const std::uint64_t p = sum_ns_ / sum_k_;
        const std::int64_t diff =
            static_cast<std::int64_t>(p) - static_cast<std::int64_t>(cycle_ns_);
        return (std::llabs(diff) * 200ll > static_cast<std::int64_t>(cycle_ns_)) ? cycle_ns_ : p;
    }

    /// Returns integer refresh divisor (2, 3, or 4) when `cap_fps` is within 4% of panel_hz / n,
    /// or 0 otherwise (uncapped, 1x refresh, non-divisor, or FG active).
    [[nodiscard]] static int MatchDivisor(std::uint64_t period_ns, int cap_fps) noexcept {
        if (period_ns == 0ull || cap_fps <= 0) {
            return 0;
        }
        const double hz = 1e9 / static_cast<double>(period_ns);
        for (int n = 2; n <= 4; ++n) {
            const double want = hz / static_cast<double>(n);
            if (std::fabs(static_cast<double>(cap_fps) - want) <= 0.04 * want) {
                return n;
            }
        }
        return 0;
    }

    /// Computes the next gamescope `desiredPresentTime` (ns, CLOCK_MONOTONIC) aligned `n` fitted
    /// refresh cycles past the last presented slot (or anchored to `last_shown_ns_`).
    [[nodiscard]] std::uint64_t NextDesiredPresentTime(std::uint64_t now_ns, int cap_fps) noexcept {
        const std::uint64_t p = FittedPeriodNs();
        const int n = MatchDivisor(p, cap_fps);
        if (p == 0ull || n == 0) {
            last_slot_ns_ = 0;
            return 0ull;
        }
        const std::uint64_t stride = p * static_cast<std::uint64_t>(n);
        std::uint64_t slot = (last_slot_ns_ != 0ull) ? (last_slot_ns_ + stride) : 0ull;
        if (slot == 0ull || slot <= now_ns || slot > now_ns + stride * 2ull) {
            if (last_shown_ns_ != 0ull && now_ns >= last_shown_ns_) {
                const std::uint64_t k = ((now_ns - last_shown_ns_) / p) + 1ull;
                slot = last_shown_ns_ + k * p;
                if (slot < now_ns + p / 4ull) {
                    slot += p;
                }
            } else {
                slot = now_ns + p / 2ull;
            }
        }
        last_slot_ns_ = slot;
        // Request ~half a refresh early so gamescope latches onto the exact target refresh edge.
        return slot > (p / 2ull) ? (slot - p / 2ull) : slot;
    }

private:
    std::uint64_t cycle_ns_ = 0;
    std::uint64_t last_shown_ns_ = 0;
    std::uint64_t last_slot_ns_ = 0;
    std::array<std::uint64_t, kWindow> ring_dt_{};
    std::array<std::uint64_t, kWindow> ring_k_{};
    std::size_t count_ = 0;
    std::size_t cursor_ = 0;
    std::uint64_t sum_ns_ = 0;
    std::uint64_t sum_k_ = 0;
};

} // namespace Vulkan::PresentPacing

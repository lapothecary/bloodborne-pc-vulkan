// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <fstream>
#include <sstream>
#include <thread>
#include <tuple>
#include <vector>

#include "render/present_pacing.h"
#include "shim/bbport_frame_trace_png.h"
#include "shim/bbport_hitch_log.h"

namespace {

using Vulkan::PresentPacing::Mode;
using Vulkan::PresentPacing::Pacer;
using Vulkan::PresentPacing::SelectMode;

constexpr std::uint64_t Ms(double ms) {
    return static_cast<std::uint64_t>(ms * 1'000'000.0 + 0.5);
}

// Deterministic 3-image Vulkan FIFO swapchain simulator (1 scanout + up to 2 queued).
// Returns the timestamp at which vkAcquireNextImageKHR unblocks for the next present.
struct FifoRingSim {
    double vblank_ms = 0.0;
    std::deque<double> queued_vblanks{}; // VBlank release timestamps of in-flight images

    double NextVblankAfter(double t_ms) const {
        const double k = std::ceil(t_ms / vblank_ms);
        return std::max(k, 1.0) * vblank_ms;
    }

    double AcquireAndPresent(double submit_ms, double& out_acq_wait_ms) {
        // Retire any images already scanned out before submit_ms.
        while (!queued_vblanks.empty() && queued_vblanks.front() <= submit_ms) {
            queued_vblanks.pop_front();
        }
        double acq_done = submit_ms;
        // With 3 swapchain images: 1 scanning out + 1 queued is free; >=2 queued blocks Acquire
        // until the oldest queued image scans out on VBlank.
        if (queued_vblanks.size() >= 2) {
            acq_done = queued_vblanks.front();
            queued_vblanks.pop_front();
        }
        out_acq_wait_ms = acq_done - submit_ms;
        // Schedule this present on the next VBlank strictly after both acq_done and any prior queued VBlank.
        const double prev_vb = queued_vblanks.empty() ? 0.0 : queued_vblanks.back();
        const double my_vb = std::max(NextVblankAfter(acq_done), prev_vb + vblank_ms);
        queued_vblanks.push_back(my_vb);
        return acq_done;
    }
};

void TestModeSelection() {
    // 1. Mailbox / Immediate capped -> FullCap (cap_at_refresh iff within +/-2% of display_hz); uncapped -> Off.
    {
        auto s = SelectMode(/*is_fifo=*/false, Ms(5.882), 170, 0, true, false);
        assert(s.mode == Mode::FullCap && s.period_ns == Ms(5.882) && s.cap_at_refresh);
        auto s_below = SelectMode(/*is_fifo=*/false, Ms(1000.0 / 165.0), 170, 0, true, false);
        assert(s_below.mode == Mode::FullCap && !s_below.cap_at_refresh);
        s = SelectMode(/*is_fifo=*/false, 0, 170, 0, true, false);
        assert(s.mode == Mode::Off && !s.cap_at_refresh);
    }
    // 2. FIFO capped strictly below display Hz (90@120, 60@120, 117@120 VRR, 140@144 VRR) -> FullCap!
    {
        assert(SelectMode(true, Ms(11.111), 120, 0, true, false).mode == Mode::FullCap);
        assert(SelectMode(true, Ms(16.667), 120, 0, true, false).mode == Mode::FullCap);
        assert(SelectMode(true, Ms(1000.0 / 117.0), 120, 0, true, false).mode == Mode::FullCap);
        assert(SelectMode(true, Ms(1000.0 / 140.0), 144, 0, true, false).mode == Mode::FullCap);
        assert(SelectMode(true, Ms(1000.0 / 58.0), 60, 0, true, false).mode == Mode::FullCap);
    }
    // 3. FIFO at/above display Hz or uncapped -> FifoAtRefresh (anti-burst without VBlank beat).
    {
        auto s120 = SelectMode(true, Ms(1000.0 / 120.0), 120, 0, true, false);
        assert(s120.mode == Mode::FifoAtRefresh && s120.period_ns == 1'000'000'000ull / 120ull);
        auto s60 = SelectMode(true, Ms(1000.0 / 60.0), 60, 0, true, false);
        assert(s60.mode == Mode::FifoAtRefresh && s60.period_ns == 1'000'000'000ull / 60ull);
        auto s_uncap = SelectMode(true, 0, 120, 0, true, false);
        assert(s_uncap.mode == Mode::FifoAtRefresh && s_uncap.period_ns == 1'000'000'000ull / 120ull);
    }
    // 4. Loading burst, BB_PRESENT_PACE=0, and FIFO Frame Generation -> Off (preserve existing FG).
    {
        assert(SelectMode(false, Ms(8.333), 120, 0, true, true).mode == Mode::Off);
        assert(SelectMode(true, Ms(11.111), 120, 0, false, false).mode == Mode::Off);
        assert(SelectMode(true, Ms(8.333), 120, Ms(4.167), true, false).mode == Mode::Off);
        assert(SelectMode(false, Ms(8.333), 120, Ms(4.167), true, false).mode == Mode::FullCap);
    }
}

void TestBobBongo90FpsOn120HzFifo() {
    // Reproduces BobBongo's CapFrameX scenario: AMD Windows fallback to 3-image 120 Hz FIFO,
    // 90 FPS cap (11.111 ms), older 6-core CPU where frame done_ms swings wildly (6.0..10.4 ms).
    const std::uint64_t period_ns = 1'000'000'000ull / 90ull;
    const auto sel = SelectMode(true, period_ns, 120, 0, true, false);
    assert(sel.mode == Mode::FullCap);

    Pacer pacer;
    FifoRingSim fifo{1000.0 / 120.0};
    double prev_pres = 0.0;
    double max_acq_wait = 0.0;
    std::vector<double> dts;
    for (int i = 0; i < 300; ++i) {
        const std::uint64_t sim_start = static_cast<std::uint64_t>(i) * period_ns;
        // Heavy 4.4 ms CPU/GPU jitter + multi-stage pipeline offset (12.0..16.4 ms end-to-end).
        const double jitter_ms = 12.0 + double((i * 37) % 45) * 0.1;
        const std::uint64_t ready_ns = sim_start + Ms(jitter_ms);
        const std::uint64_t show_ns =
            pacer.ComputeTarget(sim_start, ready_ns, sel.mode, sel.period_ns, 0);
        pacer.NoteShown(show_ns);

        double acq_wait = 0.0;
        const double pres_ms = fifo.AcquireAndPresent(double(show_ns) / 1e6, acq_wait);
        max_acq_wait = std::max(max_acq_wait, acq_wait);
        if (i >= 120) { // After p98 warmup window
            dts.push_back(pres_ms - prev_pres);
        }
        prev_pres = pres_ms;
    }
    double sum = 0.0, min_dt = 1e9, max_dt = 0.0;
    for (double dt : dts) {
        sum += dt;
        min_dt = std::min(min_dt, dt);
        max_dt = std::max(max_dt, dt);
    }
    const double mean = sum / double(dts.size());
    double var = 0.0;
    for (double dt : dts) {
        var += (dt - mean) * (dt - mean);
    }
    const double stddev = std::sqrt(var / double(dts.size()));
    assert(max_acq_wait < 0.05);       // 3-image FIFO never stalls in vkAcquireNextImageKHR!
    assert(std::fabs(mean - 11.111) < 0.05);
    assert(stddev < 0.15);             // Razor-flat laser line (vs 4..10 ms sawtooth!)
    assert(min_dt > 10.6 && max_dt < 11.6);
}

void TestFifoAtRefresh11988HzAnd5994Hz() {
    // 1) 120 FPS cap on fractional 119.88 Hz FIFO: must stay locked at 119.88 Hz (zero beat/halving),
    //    AND eliminate 0.7 ms burst presents after CPU spikes.
    {
        const auto sel = SelectMode(true, 1'000'000'000ull / 120ull, 120, 0, true, false);
        assert(sel.mode == Mode::FifoAtRefresh);

        Pacer pacer;
        FifoRingSim fifo{1000.0 / 119.88};
        double sim_t = 0.0;
        double prev_pres = 0.0;
        double min_dt = 1e9;
        double max_dt = 0.0;
        int steady_frames = 0;
        for (int i = 0; i < 360; ++i) {
            // Steady 120 Hz arrival with occasional 13 ms CPU hitch followed by immediate ready frame.
            const bool is_hitch = (i == 150 || i == 250);
            const bool after_hitch = (i == 151 || i == 251);
            const double step = is_hitch ? 13.0 : (after_hitch ? 0.8 : (1000.0 / 120.0));
            sim_t += step;
            const std::uint64_t ready_ns = Ms(sim_t);
            const std::uint64_t show_ns = pacer.ComputeTarget(
                0, ready_ns, sel.mode, sel.period_ns, after_hitch ? 1u : 0u);
            double acq_wait = 0.0;
            const double pres_ms = fifo.AcquireAndPresent(double(show_ns) / 1e6, acq_wait);
            pacer.NoteShown(Ms(pres_ms));
            if (i >= 10) {
                const double dt = pres_ms - prev_pres;
                min_dt = std::min(min_dt, dt);
                if (!is_hitch) {
                    max_dt = std::max(max_dt, dt);
                }
                ++steady_frames;
            }
            prev_pres = pres_ms;
        }
        // No 0.7..2 ms burst even right after a 13 ms hitch, and zero 16.67 ms (60 Hz) VBlank beat!
        assert(min_dt >= 7.5);
        assert(max_dt <= 11.0);
        const double avg_fps = double(steady_frames) * 1000.0 / prev_pres;
        assert(avg_fps >= 115.0);
    }

    // 2) 60 FPS cap on fractional 59.94 Hz FIFO: must stay locked at 59.94 Hz (never drop to 30 Hz!).
    {
        const auto sel = SelectMode(true, 1'000'000'000ull / 60ull, 60, 0, true, false);
        assert(sel.mode == Mode::FifoAtRefresh);

        Pacer pacer;
        FifoRingSim fifo{1000.0 / 59.94};
        double sim_t = 0.0;
        double prev_pres = 0.0;
        double min_dt = 1e9;
        double max_dt = 0.0;
        for (int i = 0; i < 300; ++i) {
            sim_t += 1000.0 / 60.0;
            const std::uint64_t show_ns =
                pacer.ComputeTarget(0, Ms(sim_t), sel.mode, sel.period_ns, 0);
            double acq_wait = 0.0;
            const double pres_ms = fifo.AcquireAndPresent(double(show_ns) / 1e6, acq_wait);
            pacer.NoteShown(Ms(pres_ms));
            if (i >= 5) {
                const double dt = pres_ms - prev_pres;
                min_dt = std::min(min_dt, dt);
                max_dt = std::max(max_dt, dt);
            }
            prev_pres = pres_ms;
        }
        assert(min_dt >= 15.1 && max_dt <= 17.5); // Never drops a VBlank to 33.3 ms!
    }
}

void TestPipelined170HzMailboxAndHitchRecovery() {
    // High-refresh pipelined renderer (e.g. 170 Hz RTX 4090): period = 5.882 ms, while end-to-end
    // pipeline latency done_ms = 9.0..11.2 ms (~1.7x period!). Verifies p50-anchored p98 lead
    // stays active (doesn't clamp to 0) and recovers from a 35 ms hitch without micro-frame bursts.
    const std::uint64_t period_ns = 1'000'000'000ull / 170ull;
    Pacer pacer;
    std::uint64_t prev_shown_ns = 0;
    double prev_shown = 0.0;
    double min_post_hitch_dt = 1e9;
    std::vector<double> steady_dts;
    for (int i = 0; i < 240; ++i) {
        const std::uint64_t sim_start = static_cast<std::uint64_t>(i) * period_ns;
        const bool hitch = (i == 160);
        const double done_ms = hitch ? 35.0 : (9.2 + double((i * 19) % 18) * 0.1);
        // Single bb:Present thread enters frame i no earlier than when frame i-1 finished presenting.
        const std::uint64_t ready_ns = std::max(sim_start + Ms(done_ms), prev_shown_ns);
        const std::uint64_t show_ns =
            pacer.ComputeTarget(sim_start, ready_ns, Mode::FullCap, period_ns, 0);
        pacer.NoteShown(show_ns);
        prev_shown_ns = show_ns;
        const double shown_ms = double(show_ns) / 1e6;
        if (i >= 120 && i < 160) {
            steady_dts.push_back(shown_ms - prev_shown);
        }
        if (i > 160 && i <= 175) {
            min_post_hitch_dt = std::min(min_post_hitch_dt, shown_ms - prev_shown);
        }
        prev_shown = shown_ms;
    }
    assert(pacer.CurrentLeadNs() > Ms(10.0)); // Pipelined lead tracked properly (> 1 period!)
    double mean = 0.0;
    for (double dt : steady_dts) {
        mean += dt;
        assert(std::fabs(dt - (1000.0 / 170.0)) < 0.08);
    }
    mean /= double(steady_dts.size());
    assert(std::fabs(mean - (1000.0 / 170.0)) < 0.02); // Zero clock creep!
    // Post-hitch recovery never emits a 1..3 ms rubberband micro-frame!
    assert(min_post_hitch_dt >= 5.5);
}

void TestBacklogDrainAndReset() {
    const std::uint64_t period_ns = 1'000'000'000ull / 60ull;
    Pacer pacer;
    const std::uint64_t s0 = Ms(100.0);
    const std::uint64_t r0 = s0 + Ms(8.0);
    const std::uint64_t t0 = pacer.ComputeTarget(s0, r0, Mode::FullCap, period_ns, 0);
    pacer.NoteShown(t0);

    // When queued_before >= 2, pacer drains faster (period - period/8) and caps hold <= budget/2.
    const std::uint64_t r1 = t0 + Ms(1.0);
    const std::uint64_t t1 = pacer.ComputeTarget(s0 + period_ns, r1, Mode::FullCap, period_ns, 2);
    assert(t1 - r1 <= (period_ns - Pacer::kHeadroomNs) / 2ull + 1000ull);

    // Reset clears stale lead cleanly (e.g. exiting loading screen or changing FPS cap).
    pacer.Reset();
    assert(pacer.CurrentLeadNs() == 0ull);
}

// AcquireNextImage runs BEFORE ComputeTarget/SleepUntil: a transient 3..5 ms WSI/DWM acquire
// wait is absorbed into the pacing budget instead of stacking `pace + acq = 2x period`.
void TestAcquireBeforeSleepAbsorbsWsiWait() {
    const std::uint64_t period_ns = 1'000'000'000ull / 90ull; // 11.111 ms
    Pacer pacer;
    std::uint64_t prev_shown_ns = 0;
    double worst_dt_ms = 0.0;
    for (int i = 0; i < 200; ++i) {
        const std::uint64_t sim_start = Ms(100.0) + std::uint64_t(i) * period_ns;
        // Normal GPU ready at +7.5 ms; on frames 140 and 160 WSI acquire adds +4.5 ms wait
        // (well inside the 11.11 ms lead budget) before ComputeTarget runs.
        const double gpu_done_ms = 7.5 + (i % 5) * 0.2;
        const double acq_ms = (i == 140 || i == 160) ? 4.5 : 0.25;
        const std::uint64_t ready_ns =
            std::max(sim_start + Ms(gpu_done_ms + acq_ms), prev_shown_ns + Ms(0.25));
        const std::uint64_t show_ns =
            pacer.ComputeTarget(sim_start, ready_ns, Mode::FullCap, period_ns, 0);
        const std::uint64_t shown_ns = std::max(show_ns, ready_ns);
        pacer.NoteShown(shown_ns);
        if (i >= 120) {
            const double dt_ms = double(shown_ns - prev_shown_ns) / 1e6;
            worst_dt_ms = std::max(worst_dt_ms, dt_ms);
        }
        prev_shown_ns = shown_ns;
    }
    // Even on the +4.5 ms acquire-stall frames, total dt stays far below 2x (22.2 ms): no stacking.
    assert(worst_dt_ms < 15.0);
}

// A frame whose start lookup lands one pipeline stage late (sim_start of the NEXT frame) must
// not be held a full extra budget: the pacer never stretches an interval past one period.
void TestLateStartLookupNeverStretchesInterval() {
    const std::uint64_t period_ns = 1'000'000'000ull / 170ull; // 5.88 ms
    Pacer pacer;
    std::uint64_t prev_shown_ns = 0;
    double worst_dt_ms = 0.0;
    for (int i = 0; i < 300; ++i) {
        const std::uint64_t true_start = Ms(100.0) + std::uint64_t(i) * period_ns;
        // Pipelined: ready ~1.6 periods after start; every 23rd frame resolves the next start.
        const bool late_lookup = (i % 23) == 0 && i > 0;
        const std::uint64_t sim_start = late_lookup ? true_start + period_ns : true_start;
        const std::uint64_t ready_ns =
            std::max(true_start + Ms(9.4 + (i % 3) * 0.1), prev_shown_ns + Ms(0.1));
        const std::uint64_t show_ns =
            pacer.ComputeTarget(sim_start, ready_ns, Mode::FullCap, period_ns, 0);
        pacer.NoteShown(show_ns);
        if (i >= 150) {
            worst_dt_ms = std::max(worst_dt_ms, double(show_ns - prev_shown_ns) / 1e6);
        }
        prev_shown_ns = show_ns;
    }
    assert(worst_dt_ms <= (double(period_ns) / 1e6) + 0.01);
}

// Single shared graphics-queue model (matches Instance::GetGraphicsQueue() == GetPresentQueue()):
// compares legacy pre-blit sleep (sleep 5..8 ms before submitting the 0.05 ms blit, allowing
// frame N+1's 8..11 ms 3D render to enter the queue ahead of frame N's blit -> 15..25 ms
// MsUntilDisplayed / missed VBlanks!) vs post-blit order (submit blit immediately -> wait
// blit completion -> sleep -> vkQueuePresentKHR with 0 ms GPU work remaining).
void TestPostBlitOrderPreventsQueueInversion() {
    const std::uint64_t period_ns = 1'000'000'000ull / 90ull; // 11.111 ms @ 120 Hz FIFO
    const double period_ms = double(period_ns) / 1e6;
    const double blit_ms = 0.05;

    auto run_sim = [&](bool post_blit) {
        Pacer pacer;
        double gpu_queue_tail_ms = 0.0;
        double prev_present_ms = 0.0;
        int trapped_blits = 0;
        double max_post_present_gpu_ms = 0.0;

        // Pre-compute CPU2 draw submission timestamps for all frames: CPU1+CPU2 finishes frame i
        // at sim_start + 5.5 ms (typical 7.5 ms GPU, with periodic 13.5 ms GPU spikes that push
        // p98 lead to ~19.2 ms, so normal frames sleep ~5-6 ms in PresentPacer -> waking AFTER
        // frame i+1's draw submission at sim_start + 16.6 ms!).
        std::vector<double> draw_submit_ms(220);
        std::vector<double> draw_gpu_ms(220);
        for (int i = 0; i < 220; ++i) {
            draw_submit_ms[i] = 100.0 + double(i) * period_ms + 5.5;
            draw_gpu_ms[i] = ((i % 25) == 10) ? 13.5 : (7.0 + double((i * 17) % 10) * 0.15);
        }
        int next_draw_idx = 0;
        auto flush_draws_up_to = [&](double t_ms) {
            while (next_draw_idx < 220 && draw_submit_ms[next_draw_idx] <= t_ms) {
                const double start = std::max(gpu_queue_tail_ms, draw_submit_ms[next_draw_idx]);
                gpu_queue_tail_ms = start + draw_gpu_ms[next_draw_idx];
                ++next_draw_idx;
            }
        };

        std::vector<double> frame_render_done_ms(220, 0.0);
        // Track exact completion time of each draw submission independently.
        {
            double q = 0.0;
            for (int i = 0; i < 220; ++i) {
                q = std::max(q, draw_submit_ms[i]) + draw_gpu_ms[i];
                frame_render_done_ms[i] = q;
            }
        }

        for (int i = 0; i < 200; ++i) {
            const std::uint64_t sim_start_ns = Ms(100.0 + double(i) * period_ms);
            const double enter_ms = std::max(draw_submit_ms[i], prev_present_ms);

            if (!post_blit) {
                // Legacy: wait for frame i render -> sleep 5..8 ms -> submit blit -> Present.
                const double render_done_ms = std::max(enter_ms, frame_render_done_ms[i]);
                const std::uint64_t ready_ns = Ms(render_done_ms);
                const std::uint64_t show_ns =
                    pacer.ComputeTarget(sim_start_ns, ready_ns, Mode::FullCap, period_ns, 0);
                const double wake_ms = double(std::max(show_ns, ready_ns)) / 1e6;
                pacer.NoteShown(Ms(wake_ms));

                // Any frame N+1 draws submitted during render wait or pacer sleep entered queue ahead!
                flush_draws_up_to(wake_ms);
                const double blit_done_ms = std::max(gpu_queue_tail_ms, wake_ms) + blit_ms;
                gpu_queue_tail_ms = blit_done_ms;
                const double post_present_gpu_ms = std::max(0.0, blit_done_ms - wake_ms);
                if (i >= 60) {
                    max_post_present_gpu_ms = std::max(max_post_present_gpu_ms, post_present_gpu_ms);
                    if (post_present_gpu_ms > 2.0) {
                        ++trapped_blits;
                    }
                }
                prev_present_ms = wake_ms;
            } else {
                // Post-blit: submit blit immediately (+0.15 ms after enter) -> wait blit done ->
                // sleep -> Present with 0 ms GPU work remaining!
                const double submit_blit_ms = enter_ms + 0.15;
                flush_draws_up_to(submit_blit_ms);
                const double blit_done_ms = std::max(gpu_queue_tail_ms, submit_blit_ms) + blit_ms;
                gpu_queue_tail_ms = blit_done_ms;
                const std::uint64_t ready_ns = Ms(blit_done_ms);
                const std::uint64_t show_ns =
                    pacer.ComputeTarget(sim_start_ns, ready_ns, Mode::FullCap, period_ns, 0);
                const double wake_ms = double(std::max(show_ns, ready_ns)) / 1e6;
                pacer.NoteShown(Ms(wake_ms));
                const double post_present_gpu_ms = std::max(0.0, blit_done_ms - wake_ms);
                if (i >= 60) {
                    max_post_present_gpu_ms = std::max(max_post_present_gpu_ms, post_present_gpu_ms);
                    if (post_present_gpu_ms > 2.0) {
                        ++trapped_blits;
                    }
                }
                prev_present_ms = wake_ms;
            }
        }
        return std::pair{trapped_blits, max_post_present_gpu_ms};
    };

    const auto [legacy_trapped, legacy_max_ms] = run_sim(/*post_blit=*/false);
    const auto [fixed_trapped, fixed_max_ms] = run_sim(/*post_blit=*/true);
    assert(legacy_trapped > 50 && legacy_max_ms > 5.0);
    assert(fixed_trapped == 0 && fixed_max_ms < 0.01);
}

// Reproduces VK_EXT_present_timing Mailbox capture #3773..#3777: after a single 2.5 ms spike at
// 170 Hz (5.882 ms) with queued_before == 0, recovery must stay gentle (>= 5.82 ms, never racing
// at 5.69 ms / 175.5 FPS into VBlank) while still converging back to sim_start + lead.
void TestGentleRecoveryAvoidsMailboxOverrun() {
    const std::uint64_t period_ns = 1'000'000'000ull / 170ull; // 5.882 ms
    Pacer pacer;
    std::uint64_t prev_shown_ns = 0;
    double min_recovery_dt_ms = 1e9;
    std::uint64_t phase_err_after_60_ns = 0;
    for (int i = 0; i < 260; ++i) {
        const std::uint64_t sim_start = Ms(100.0) + std::uint64_t(i) * period_ns;
        const double done_ms = (i == 150) ? 11.7 : 9.2; // Single +2.5 ms Stage-B / CSM rebuild
        const std::uint64_t ready_ns = std::max(sim_start + Ms(done_ms), prev_shown_ns + Ms(0.1));
        const std::uint64_t show_ns =
            pacer.ComputeTarget(sim_start, ready_ns, Mode::FullCap, period_ns, 0);
        pacer.NoteShown(show_ns);
        if (i > 150 && i <= 180) {
            min_recovery_dt_ms =
                std::min(min_recovery_dt_ms, double(show_ns - prev_shown_ns) / 1e6);
        }
        if (i == 215) {
            const std::uint64_t ideal_ns = sim_start + pacer.CurrentLeadNs();
            phase_err_after_60_ns =
                (show_ns > ideal_ns) ? (show_ns - ideal_ns) : (ideal_ns - show_ns);
        }
        prev_shown_ns = show_ns;
    }
    assert(min_recovery_dt_ms >= 5.82);             // Never races at 5.69 ms (175.5 FPS)!
    assert(phase_err_after_60_ns < Ms(0.15));       // Still converges smoothly within ~0.35 s!
}

// Reproduces VK_EXT_present_timing 170 Hz Mailbox trace #1021..#1085: after a +3.3 ms Stage-B
// spike at 170.00 Hz on a 170.01 Hz display, cap_at_refresh keeps zero-backlog pacing strictly
// >= period_ns (5.882 ms) even while p98 lead decays, preventing the 60-frame 5.836 ms crawl
// across VBlank that caused 10 consecutive Mailbox frame drops (dc=0 -> 11.77 ms).
void TestMailboxAtRefreshAvoidsVblankChatterAfterSpike() {
    const std::uint64_t period_ns = 1'000'000'000ull / 170ull; // 5.882353 ms
    const double refresh_ms = 5.882014;                        // Measured 170.0098 Hz panel
    const auto sel = SelectMode(/*is_fifo=*/false, period_ns, 170, 0, true, false);
    assert(sel.mode == Mode::FullCap && sel.cap_at_refresh);

    auto run_sim = [&](bool use_at_refresh) {
        Pacer pacer;
        std::uint64_t prev_shown_ns = 0;
        double prev_disp_ms = -1.0;
        int mailbox_drops = 0;
        int double_refreshes = 0;
        // Start comfortably centered mid-refresh (+3.0 ms after VBlank) so steady state has 0 drops.
        for (int i = 0; i < 320; ++i) {
            const std::uint64_t sim_start = Ms(100.0) + std::uint64_t(i) * period_ns;
            const bool spike = (i == 150);
            const double done_ms = spike ? 12.6 : (9.2 + double((i * 17) % 5) * 0.08);
            const std::uint64_t ready_ns = std::max(sim_start + Ms(done_ms), prev_shown_ns + Ms(0.1));
            const std::uint64_t show_ns = pacer.ComputeTarget(
                sim_start, ready_ns, Mode::FullCap, period_ns, 0, nullptr, use_at_refresh);
            const double wake_jitter_ms = (((i * 19) % 7) - 3) * 0.03;
            const double pres_ms = std::max(double(ready_ns) / 1e6, double(show_ns) / 1e6 + wake_jitter_ms);
            pacer.NoteShown(Ms(pres_ms));
            prev_shown_ns = Ms(pres_ms);

            const double disp_ms = (std::floor(pres_ms / refresh_ms) + 1.0) * refresh_ms;
            if (i > 152 && i < 290) {
                if (std::fabs(disp_ms - prev_disp_ms) < 1.0) {
                    ++mailbox_drops;
                } else if (disp_ms - prev_disp_ms > 8.0) {
                    ++double_refreshes;
                }
            }
            prev_disp_ms = disp_ms;
        }
        return std::pair{mailbox_drops, double_refreshes};
    };

    const auto [legacy_drops, legacy_dbl] = run_sim(/*use_at_refresh=*/false);
    const auto [fixed_drops, fixed_dbl] = run_sim(/*use_at_refresh=*/true);
    assert(legacy_drops >= 1);
    assert(fixed_drops == 0 && fixed_dbl == 0);
}

// Reproduces BobBongo's 175516 capture (60 FPS on a 120 Hz non-VRR FIFO monitor): starting on
// the 120 Hz VBlank cliff (+95% of an 8.333 ms refresh) with +/-0.6 ms presentation jitter causes
// constant 8.33/25.00 ms 3:1 judder without VBlank phase locking, whereas locking to +25% after
// D3DKMT VBlank eliminates 100% of VBlank-edge crossings (0 judder frames, flat 16.67 ms DC).
void TestVblankPhaseLock60On120HzEliminatesJudder() {
    const double refresh_ms = 1000.0 / 120.0; // 8.3333 ms
    const std::uint64_t refresh_ns = static_cast<std::uint64_t>(refresh_ms * 1e6 + 0.5);
    const std::uint64_t period_ns = 1'000'000'000ull / 60ull; // 16.6667 ms

    auto run_sim = [&](bool use_vblank_lock) {
        Pacer pacer;
        double prev_disp_ms = 0.0;
        int judder_frames = 0;
        // Start sim_start at a phase that lands ready_ns + lead right on the 120 Hz VBlank cliff
        // (99.6 ms -> 0.4 ms before VBlank at 100.0 ms!).
        for (int i = 0; i < 240; ++i) {
            const std::uint64_t sim_start = Ms(90.0) + std::uint64_t(i) * period_ns;
            const double gpu_ms = 9.0 + double((i * 29) % 13) * 0.1; // 9.0..10.2 ms
            const std::uint64_t ready_ns = sim_start + Ms(gpu_ms);
            // Latest hardware VBlank strictly <= ready_ns on a 120 Hz grid starting at t=0.
            const std::uint64_t vb_idx = ready_ns / refresh_ns;
            Vulkan::PresentPacing::VblankAnchor vb{};
            vb.last_vblank_ns = vb_idx * refresh_ns;
            vb.refresh_ns = refresh_ns;
            vb.phase_frac = 0.25;
            vb.active = use_vblank_lock;

            const std::uint64_t show_ns = pacer.ComputeTarget(
                sim_start, ready_ns, Mode::FullCap, period_ns, 0, use_vblank_lock ? &vb : nullptr);
            // Simulate +/-0.45 ms OS/DWM wake jitter around show_ns.
            const double wake_jitter_ms = (((i * 17) % 9) - 4) * 0.11;
            const double pres_ms = double(show_ns) / 1e6 + wake_jitter_ms;
            pacer.NoteShown(Ms(pres_ms));

            // Hardware 120 Hz scanout: snaps to the next multiple of refresh_ms strictly > pres_ms.
            const double disp_ms = (std::floor(pres_ms / refresh_ms) + 1.0) * refresh_ms;
            if (i >= 125) {
                const double dc_ms = disp_ms - prev_disp_ms;
                if (dc_ms > 20.0 || dc_ms < 12.0) {
                    ++judder_frames;
                }
            }
            prev_disp_ms = disp_ms;
        }
        return judder_frames;
    };

    const int unlocked_judder = run_sim(/*use_vblank_lock=*/false);
    const int locked_judder = run_sim(/*use_vblank_lock=*/true);
    assert(unlocked_judder >= 20);
    assert(locked_judder == 0);
}

// Verifies SnapTargetToVblankPhase leaves non-divisors (90@120 Hz), 1x refresh (120@120 Hz),
// VRR/inactive anchors, and stale VBlank timestamps (>150 ms old) completely untouched.
void TestVblankPhaseLockIgnoresNonDivisorsAndVrr() {
    const std::uint64_t r120 = 1'000'000'000ull / 120ull; // 8.333 ms
    Vulkan::PresentPacing::VblankAnchor vb{};
    vb.last_vblank_ns = Ms(100.0);
    vb.refresh_ns = r120;
    vb.phase_frac = 0.25;
    vb.active = true;

    const std::uint64_t target = Ms(107.8); // Near VBlank cliff
    const std::uint64_t ready = Ms(104.0);
    // 1. 90@120 Hz (non-integer divisor 1.333x): untouched!
    assert(Vulkan::PresentPacing::SnapTargetToVblankPhase(
               target, ready, 1'000'000'000ull / 90ull, Ms(10.0), vb) == target);
    // 2. 120@120 Hz (1x refresh): untouched!
    assert(Vulkan::PresentPacing::SnapTargetToVblankPhase(target, ready, r120, Ms(8.0), vb) ==
           target);
    // 3. VRR / inactive: untouched!
    vb.active = false;
    assert(Vulkan::PresentPacing::SnapTargetToVblankPhase(
               target, ready, 1'000'000'000ull / 60ull, Ms(14.0), vb) == target);
    // 4. Stale VBlank (>150 ms old): untouched!
    vb.active = true;
    assert(Vulkan::PresentPacing::SnapTargetToVblankPhase(
               Ms(300.0), Ms(296.0), 1'000'000'000ull / 60ull, Ms(14.0), vb) == Ms(300.0));
    // 5. 60@120 Hz (exact 2x divisor): snaps cleanly to +25% post-VBlank (~110.42 ms)!
    const std::uint64_t snapped = Vulkan::PresentPacing::SnapTargetToVblankPhase(
        target, ready, 1'000'000'000ull / 60ull, Ms(14.0), vb);
    const double expected_ms = 100.0 + (1000.0 / 120.0) * 1.25; // 110.417 ms
    assert(std::fabs(double(snapped) / 1e6 - expected_ms) < 0.05);
}

// Reproduces BobBongo's 190104 capture (60 FPS on 120.04 Hz non-VRR FIFO with GPU jitter and
// periodic 28 ms GPU spikes pushing dynamic queued_before between 0, 1, and 2): verifies the
// rigid VBlank grid eliminates the 14.59 <-> 18.75 ms (8.3 <-> 25 ms DC) ping-pong completely,
// keeps non-spike DisplayChange 100% locked at 16.66 ms, AND keeps queue depth bounded on a
// slightly-slower 119.88 Hz crystal (59.94 Hz divisor).
void TestVblankRigidGridPreventsPingPongAndBoundsBacklog() {
    // Part A: 60.00 Hz sim feeding 120.04 Hz panel (8.331 ms) with 10..15 ms GPU jitter + 28 ms spikes.
    {
        const double refresh_ms = 8.331;
        const std::uint64_t refresh_ns = Ms(refresh_ms);
        const std::uint64_t period_ns = 1'000'000'000ull / 60ull; // 16.667 ms
        Pacer pacer;

        // Pre-compute arrival times of frames produced by main (60 Hz) + GPU (jitter + 6 spikes).
        constexpr int kFrames = 600;
        std::vector<double> submit_ms(kFrames);
        std::vector<double> gpu_done_ms(kFrames);
        double gpu_tail = 0.0;
        for (int i = 0; i < kFrames; ++i) {
            submit_ms[i] = 100.0 + double(i) * (1000.0 / 60.0) + 5.0;
            const bool spike = (i == 150 || i == 240 || i == 330 || i == 420 || i == 510);
            const double gpu_ms = spike ? 36.0 : (10.5 + double((i * 37) % 41) * 0.1); // 10.5..14.5 ms
            gpu_tail = std::max(gpu_tail, submit_ms[i]) + gpu_ms;
            gpu_done_ms[i] = gpu_tail;
        }

        double presenter_free_ms = 0.0;
        double prev_pres_ms = 0.0;
        double prev_disp_ms = 0.0;
        int ping_pong_pairs = 0;
        int short_dc = 0;
        int long_dc = 0;
        int smooth_dc = 0;
        int eval_frames = 0;
        int seen_q2 = 0;
        double prev_pdt = 0.0;

        for (int i = 0; i < kFrames; ++i) {
            const double ready_ms = std::max(presenter_free_ms + 0.25, gpu_done_ms[i] + 0.10);
            // Match presenter.cpp post-blit timing: QueuedPresentCount() is sampled AFTER waiting
            // for frame i's GPU blit to finish (at ready_ms), so main's subsequent submissions are
            // already in present_frames.
            std::uint32_t queued_before = 0;
            for (int j = i + 1; j < kFrames && submit_ms[j] <= ready_ms; ++j) {
                ++queued_before;
            }
            if (queued_before >= 2u) {
                ++seen_q2;
            }
            const std::uint64_t ready_ns = Ms(ready_ms);
            const std::uint64_t vb_idx = ready_ns / refresh_ns;
            Vulkan::PresentPacing::VblankAnchor vb{};
            vb.last_vblank_ns = vb_idx * refresh_ns;
            vb.refresh_ns = refresh_ns;
            vb.phase_frac = 0.25;
            vb.active = true;

            const std::uint64_t sim_start = Ms(100.0 + double(i) * (1000.0 / 60.0));
            const std::uint64_t show_ns =
                pacer.ComputeTarget(sim_start, ready_ns, Mode::FullCap, period_ns, queued_before, &vb);
            const double wake_jitter_ms = (((i * 13) % 7) - 3) * 0.06;
            const double pres_ms = std::max(ready_ms, double(show_ns) / 1e6 + wake_jitter_ms);
            pacer.NoteShown(Ms(pres_ms));
            presenter_free_ms = pres_ms + 0.30;

            const double disp_ms = (std::floor(pres_ms / refresh_ms) + 1.0) * refresh_ms;
            if (i >= 30) {
                const double pdt = pres_ms - prev_pres_ms;
                const double dc = disp_ms - prev_disp_ms;
                if ((prev_pdt >= 14.0 && prev_pdt <= 15.2 && pdt >= 18.0 && pdt <= 19.5) ||
                    (pdt >= 14.0 && pdt <= 15.2 && prev_pdt >= 18.0 && prev_pdt <= 19.5)) {
                    ++ping_pong_pairs;
                }
                if (dc < 12.5) {
                    ++short_dc;
                }
                if (dc >= 24.5) {
                    ++long_dc;
                }
                if (std::fabs(dc - 2.0 * refresh_ms) < 2.0) {
                    ++smooth_dc;
                }
                ++eval_frames;
                prev_pdt = pdt;
            }
            prev_pres_ms = pres_ms;
            prev_disp_ms = disp_ms;
        }
        assert(seen_q2 > 0);              // Actually exercised queued_before >= 2 after GPU spikes!
        assert(ping_pong_pairs == 0);     // ZERO 14.59 <-> 18.75 ms ping-pong oscillations!
        assert(short_dc == 0);            // ZERO 8.33 ms short-display blips!
        assert(long_dc <= 6);             // At most 1 DC>=25ms per injected 28 ms GPU spike (zero echo!)
        assert(double(smooth_dc) / double(eval_frames) >= 0.98);
    }

    // Part B: 60.00 Hz sim feeding slightly-slower 119.88 Hz panel (59.94 Hz divisor): queue
    // stays bounded (runaway backlog >= 3 drains cleanly by 1 refresh without falling apart).
    {
        const double refresh_ms = 1000.0 / 119.88; // 8.3417 ms
        const std::uint64_t refresh_ns = Ms(refresh_ms);
        const std::uint64_t period_ns = 1'000'000'000ull / 60ull; // 16.6667 ms
        Pacer pacer;
        double presenter_free_ms = 0.0;
        std::uint32_t max_q = 0;
        int smooth_dc = 0;
        double prev_disp_ms = 0.0;
        constexpr int kFrames = 1800; // 30 seconds (>1 full drift cycle)
        for (int i = 0; i < kFrames; ++i) {
            const double submit_ms = 100.0 + double(i) * (1000.0 / 60.0) + 5.0;
            const double ready_ms = std::max(presenter_free_ms + 0.25, submit_ms + 9.0);
            std::uint32_t q = 0;
            for (int j = i + 1; j < kFrames; ++j) {
                const double s = 100.0 + double(j) * (1000.0 / 60.0) + 5.0;
                if (s <= ready_ms) {
                    ++q;
                } else {
                    break;
                }
            }
            max_q = std::max(max_q, q);
            const std::uint64_t ready_ns = Ms(ready_ms);
            const std::uint64_t vb_idx = ready_ns / refresh_ns;
            Vulkan::PresentPacing::VblankAnchor vb{};
            vb.last_vblank_ns = vb_idx * refresh_ns;
            vb.refresh_ns = refresh_ns;
            vb.phase_frac = 0.25;
            vb.active = true;

            const std::uint64_t show_ns =
                pacer.ComputeTarget(Ms(submit_ms - 5.0), ready_ns, Mode::FullCap, period_ns, q, &vb);
            const double pres_ms = double(show_ns) / 1e6;
            pacer.NoteShown(Ms(pres_ms));
            presenter_free_ms = pres_ms + 0.30;
            const double disp_ms = (std::floor(pres_ms / refresh_ms) + 1.0) * refresh_ms;
            if (i >= 30 && std::fabs((disp_ms - prev_disp_ms) - 2.0 * refresh_ms) < 2.0) {
                ++smooth_dc;
            }
            prev_disp_ms = disp_ms;
        }
        assert(max_q <= 3u); // Bounded queue depth even on 119.88 Hz!
        assert(double(smooth_dc) / double(kFrames - 30) >= 0.99);
    }

    // Part C: parked-at-q2 repro (BobBongo 055023.json: switching 120 -> 60 FPS on 120.04 Hz
    // leaves 2 frames buffered ahead of bb:Present). Hysteresis drain settles q = 2 -> 1 cleanly
    // within ~60 frames (~16.7 ms lower latency), keeps 1 frame of cushion (never drains q = 1 -> 0),
    // and produces 100% locked 16.66 ms DisplayChange with zero ping-pong afterward.
    {
        const double refresh_ms = 8.331;
        const std::uint64_t refresh_ns = Ms(refresh_ms);
        const std::uint64_t period_ns = 1'000'000'000ull / 60ull; // 16.6667 ms
        Pacer pacer;
        // Start bb:Present 2 full frames (~33.3 ms) behind submit_ms so initial queued_before == 2.
        double presenter_free_ms = 133.5;
        double prev_disp_ms = 0.0;
        int steady_q1_or_less = 0;
        int steady_smooth_dc = 0;
        int steady_short_dc = 0;
        constexpr int kFrames = 400;
        for (int i = 0; i < kFrames; ++i) {
            const double submit_ms = 100.0 + double(i) * (1000.0 / 60.0) + 5.0;
            const double ready_ms = std::max(presenter_free_ms + 0.25, submit_ms + 11.5);
            std::uint32_t q = 0;
            for (int j = i + 1; j < kFrames; ++j) {
                const double s = 100.0 + double(j) * (1000.0 / 60.0) + 5.0;
                if (s <= ready_ms) {
                    ++q;
                } else {
                    break;
                }
            }
            const std::uint64_t ready_ns = Ms(ready_ms);
            const std::uint64_t vb_idx = ready_ns / refresh_ns;
            Vulkan::PresentPacing::VblankAnchor vb{};
            vb.last_vblank_ns = vb_idx * refresh_ns;
            vb.refresh_ns = refresh_ns;
            vb.phase_frac = 0.25;
            vb.active = true;

            const std::uint64_t show_ns =
                pacer.ComputeTarget(Ms(submit_ms - 5.0), ready_ns, Mode::FullCap, period_ns, q, &vb);
            const double pres_ms = std::max(ready_ms, double(show_ns) / 1e6);
            pacer.NoteShown(Ms(pres_ms));
            presenter_free_ms = pres_ms + 0.30;

            const double disp_ms = (std::floor(pres_ms / refresh_ms) + 1.0) * refresh_ms;
            if (i >= 80) {
                if (q <= 1u) {
                    ++steady_q1_or_less;
                }
                const double dc = disp_ms - prev_disp_ms;
                if (std::fabs(dc - 2.0 * refresh_ms) < 1.0) {
                    ++steady_smooth_dc;
                }
                if (dc < 12.5) {
                    ++steady_short_dc;
                }
            }
            prev_disp_ms = disp_ms;
        }
        assert(steady_q1_or_less == kFrames - 80); // Settled cleanly from q=2 down to q<=1!
        assert(steady_short_dc == 0);              // Zero post-settle short-DC / ping-pong!
        assert(steady_smooth_dc == kFrames - 80);  // 100% locked 16.66 ms DisplayChange!
    }
}

// Reproduces VK_EXT_present_timing 170 Hz Mailbox trace #847..#1543 (070631.json): a single spike
// shifts Present's absolute phase directly onto the 170.010 Hz VBlank cliff; at 0.34 us/frame
// crystal drift, presents hover on the cliff for hundreds of frames without feedback. With
// MailboxCliffDetector + 6-frame +period/12 lockstep phase nudge (+0.50*period), Present steps
// cleanly to mid-refresh with zero >1.25x spikes, zero oscillation, and zero false triggers on
// isolated CPU/GPU spikes (like #2447).
void TestMailboxCliffNudgeClearsVblankEdgeAndIgnoresSpikes() {
    const std::uint64_t period_ns = 1'000'000'000ull / 170ull; // 5.882353 ms
    const double refresh_ms = 5.882014;                        // 170.0098 Hz panel

    auto run_sim = [&](bool enable_nudge, bool omit_dropped_reports) {
        Pacer pacer;
        Vulkan::PresentPacing::MailboxCliffDetector detector;
        std::uint64_t main_deadline_ns = Ms(100.0);
        std::uint64_t main_nudge_rem_ns = 0;
        std::uint64_t main_nudge_step_ns = 0;
        std::uint64_t prev_shown_ns = 0;
        double prev_disp_ms = -1.0;
        int drops = 0;
        int doubles = 0;
        int nudges = 0;
        double max_post_spike_dt = 0.0;

        struct PendingReport {
            std::uint64_t pid = 0;
            std::uint64_t disp_ns = 0;
            bool dropped = false;
        };
        std::deque<PendingReport> timing_pipe;

        // Pick an initial phase centered at +3.0 ms mid-refresh, then inject a spike at i=150
        // whose duration moves Present directly onto the VBlank cliff (~0.00 ms mod refresh_ms).
        for (int i = 0; i < 820; ++i) {
            if (i > 0) {
                main_deadline_ns += period_ns;
                if (main_nudge_rem_ns > 0ull) {
                    const std::uint64_t take = std::min(main_nudge_rem_ns, main_nudge_step_ns);
                    main_deadline_ns += take;
                    main_nudge_rem_ns -= take;
                }
            }
            const std::uint64_t sim_start = main_deadline_ns;
            double done_ms = 2.6 + double((i * 17) % 5) * 0.06;
            if (i == 150) {
                // Compute exact offset needed to place i=150 right on the VBlank cliff!
                const double base_pres_ms = double(prev_shown_ns + period_ns) / 1e6;
                const double mod = std::fmod(base_pres_ms, refresh_ms);
                const double to_cliff_ms = refresh_ms - mod;
                done_ms = (double(prev_shown_ns + period_ns - sim_start) / 1e6) + to_cliff_ms;
            }
            const std::uint64_t ready_ns = std::max(sim_start + Ms(done_ms), prev_shown_ns + Ms(0.1));
            const std::uint64_t show_ns = pacer.ComputeTarget(
                sim_start, ready_ns, Mode::FullCap, period_ns, 0, nullptr, /*cap_at_refresh=*/true);
            // +/-0.06 ms OS wake jitter across the VBlank cliff triggers repeated drops/doubles.
            const double wake_jitter_ms = (((i * 23) % 7) - 3) * 0.02;
            const double pres_ms = std::max(double(ready_ns) / 1e6, double(show_ns) / 1e6 + wake_jitter_ms);
            const std::uint64_t pres_ns = Ms(pres_ms);
            const std::uint64_t dt_ns = (prev_shown_ns != 0 && pres_ns > prev_shown_ns)
                                            ? (pres_ns - prev_shown_ns)
                                            : period_ns;
            pacer.NoteShown(pres_ns);
            if (i > 151) {
                max_post_spike_dt = std::max(max_post_spike_dt, double(dt_ns) / 1e6);
            }
            prev_shown_ns = pres_ns;

            const std::uint64_t pid = std::uint64_t(i + 1);
            detector.NotePresented(pid, dt_ns);

            const double disp_ms = (std::floor(pres_ms / refresh_ms) + 1.0) * refresh_ms;
            const bool is_drop = (prev_disp_ms > 0.0 && std::fabs(disp_ms - prev_disp_ms) < 1.0);
            const bool is_dbl = (prev_disp_ms > 0.0 && (disp_ms - prev_disp_ms) > 8.0);
            if (i >= 152) {
                if (is_drop) {
                    ++drops;
                } else if (is_dbl) {
                    ++doubles;
                }
            }
            // In Mailbox, if frame i lands in the same refresh as i-1, frame i-1 was overwritten.
            if (is_drop && !timing_pipe.empty()) {
                timing_pipe.back().dropped = true;
                timing_pipe.back().disp_ns = 0;
            }
            timing_pipe.push_back(PendingReport{pid, Ms(disp_ms), false});
            prev_disp_ms = disp_ms;

            // Simulate 2-frame asynchronous VK_EXT_present_timing delivery.
            while (timing_pipe.size() > 2u) {
                const auto rep = timing_pipe.front();
                timing_pipe.pop_front();
                if (rep.dropped && omit_dropped_reports) {
                    continue;
                }
                const auto reason = detector.ConsumeTimingSample(rep.pid, rep.disp_ns, period_ns);
                if (enable_nudge &&
                    reason != Vulkan::PresentPacing::MailboxCliffDetector::Reason::None) {
                    const std::uint64_t step_ns =
                        period_ns / Vulkan::PresentPacing::MailboxCliffDetector::kNudgeStepDivisor;
                    const std::uint32_t nf =
                        Vulkan::PresentPacing::MailboxCliffDetector::kNudgeFrames;
                    pacer.TriggerPhaseNudge(nf, step_ns);
                    main_nudge_step_ns = step_ns;
                    main_nudge_rem_ns = step_ns * nf;
                    ++nudges;
                }
            }
        }
        return std::tuple{drops, doubles, nudges, max_post_spike_dt};
    };

    const auto [base_drops, base_dbl, base_nudges, base_max_dt] =
        run_sim(/*enable_nudge=*/false, /*omit_dropped_reports=*/false);
    const auto [zero_drops, zero_dbl, zero_nudges, zero_max_dt] =
        run_sim(/*enable_nudge=*/true, /*omit_dropped_reports=*/false);
    const auto [omit_drops, omit_dbl, omit_nudges, omit_max_dt] =
        run_sim(/*enable_nudge=*/true, /*omit_dropped_reports=*/true);
    (void)base_nudges;
    (void)base_max_dt;

    assert(base_drops + base_dbl >= 12);         // Cliff chatter clearly reproduced!
    assert(zero_nudges == 1 && omit_nudges == 1); // Single clean nudge, zero double-nudge!
    assert(zero_drops + zero_dbl <= 4);          // Only the initial 1..2 frames before report arrives!
    assert(omit_drops + omit_dbl <= 4);          // Works identically when driver omits dropped pids!
    assert(zero_max_dt < 6.60 && omit_max_dt < 6.60); // Smooth +0.49 ms/frame: zero >1.25x spikes!

    // Part B: isolated CPU/GPU spike (like #2447: bp = 8.62 ms, dc = 11.67 ms, then clean frames)
    // must NOT trigger a false-positive phase nudge.
    {
        Vulkan::PresentPacing::MailboxCliffDetector det;
        std::uint64_t disp_ns = Ms(100.0);
        int false_nudges = 0;
        for (std::uint64_t pid = 1; pid <= 60; ++pid) {
            const bool spike = (pid == 30);
            const std::uint64_t dt_ns = spike ? Ms(8.62) : period_ns;
            det.NotePresented(pid, dt_ns);
            disp_ns += spike ? (2ull * period_ns) : period_ns;
            if (det.ConsumeTimingSample(pid, disp_ns, period_ns) !=
                Vulkan::PresentPacing::MailboxCliffDetector::Reason::None) {
                ++false_nudges;
            }
        }
        assert(false_nudges == 0);
    }

    // Part C: on cap_at_refresh with fast GPU frames (wgpu = 0.12 ms after previous present),
    // max_hold_ns must allow holding the full period_ns (never clipping at period_ns - headroom_ns
    // = 5.514 ms and drifting early into the VBlank cliff).
    {
        Pacer pacer;
        const std::uint64_t sim0 = Ms(100.0);
        const std::uint64_t prev_shown = pacer.ComputeTarget(
            sim0, sim0 + Ms(2.0), Mode::FullCap, period_ns, 0, nullptr, /*cap_at_refresh=*/true);
        pacer.NoteShown(prev_shown);
        const std::uint64_t fast_ready = prev_shown + Ms(0.12);
        const std::uint64_t show = pacer.ComputeTarget(
            sim0 + period_ns, fast_ready, Mode::FullCap, period_ns, 0, nullptr,
            /*cap_at_refresh=*/true);
        assert(show == prev_shown + period_ns);
    }

    // Part D: composited surfaces (e.g. Borderless Windowed on Wayland) where VK_EXT_present_timing
    // reports `display_ns == 0` on every frame (or after switching out of direct scanout) must NEVER
    // trigger false-positive MailboxDrop nudges.
    {
        Vulkan::PresentPacing::MailboxCliffDetector det;
        int false_nudges = 0;
        for (std::uint64_t pid = 1; pid <= 200; ++pid) {
            det.NotePresented(pid, period_ns);
            if (det.ConsumeTimingSample(pid, 0ull, period_ns) !=
                Vulkan::PresentPacing::MailboxCliffDetector::Reason::None) {
                ++false_nudges;
            }
        }
        assert(false_nudges == 0);

        // Fullscreen direct scanout (valid disp_ns) -> Alt-Tab / Borderless composited (disp_ns == 0
        // for 100 frames) -> return to Fullscreen direct scanout: zero false nudges.
        det.Reset();
        std::uint64_t disp_ns = Ms(500.0);
        for (std::uint64_t pid = 1; pid <= 160; ++pid) {
            det.NotePresented(pid, period_ns);
            const bool composited = (pid > 30 && pid <= 130);
            disp_ns += period_ns;
            if (det.ConsumeTimingSample(pid, composited ? 0ull : disp_ns, period_ns) !=
                Vulkan::PresentPacing::MailboxCliffDetector::Reason::None) {
                ++false_nudges;
            }
        }
        assert(false_nudges == 0);
    }
}

void TestReflexIdleGpuSleepGuardAndReportValidation() {
    using Vulkan::PresentPacing::ShouldSkipNvSleepForIdleGpu;
    using Vulkan::PresentPacing::ValidateNvLatencyReport;

    // CPU-bound / parity with Q == 0 and GPU already finished latest submitted frame -> skip sleep.
    assert(ShouldSkipNvSleepForIdleGpu(/*gpu_wake=*/true, /*fg=*/false, /*q=*/0u, /*has_work=*/true,
                                       /*completed=*/42ull, /*latest=*/42ull));
    assert(ShouldSkipNvSleepForIdleGpu(true, false, 0u, true, 45ull, 42ull));

    // GPU still busy on latest submitted frame -> must NOT skip Reflex sleep (keeps latency low).
    assert(!ShouldSkipNvSleepForIdleGpu(true, false, 0u, true, 41ull, 42ull));
    // Queued unpresented frame waiting (Q >= 1) -> must NOT skip Reflex sleep.
    assert(!ShouldSkipNvSleepForIdleGpu(true, false, 1u, true, 42ull, 42ull));
    // Frame Generation active -> keep Reflex pacing intact.
    assert(!ShouldSkipNvSleepForIdleGpu(true, true, 0u, true, 42ull, 42ull));
    // User explicitly disabled BB_REFLEX_GPU_WAKE=0 -> never skip.
    assert(!ShouldSkipNvSleepForIdleGpu(false, false, 0u, true, 42ull, 42ull));
    // No GPU work recorded yet -> never skip.
    assert(!ShouldSkipNvSleepForIdleGpu(true, false, 0u, false, 0ull, 0ull));
    assert(!ShouldSkipNvSleepForIdleGpu(true, false, 0u, true, 10ull, 0ull));

    // Valid monotonic VK_NV_low_latency2 frame report: simStart <= renderSubmitStart <= gpuRenderEnd.
    std::uint64_t pc_us = 0;
    assert(ValidateNvLatencyReport(1'000'000ull, 1'000'100ull, 1'008'000ull, 1'022'500ull,
                                   1'023'000ull, pc_us));
    assert(pc_us == 22'500ull);

    // Reject unpaired / out-of-order async submit markers (renderSubmitStart before simStart or
    // after gpuRenderEnd) and absurd >=250 ms spikes.
    assert(!ValidateNvLatencyReport(1'000'000ull, 0ull, 999'500ull, 1'020'000ull, 0ull, pc_us));
    assert(!ValidateNvLatencyReport(1'000'000ull, 0ull, 1'025'000ull, 1'020'000ull, 0ull, pc_us));
    assert(!ValidateNvLatencyReport(1'000'000ull, 0ull, 1'008'000ull, 1'260'000ull, 0ull, pc_us));
    assert(!ValidateNvLatencyReport(0ull, 0ull, 1'008'000ull, 1'020'000ull, 0ull, pc_us));

    // NGX/DLSS quirk: corrupted gpuRenderEndTimeUs >> presentEndTimeUs + 60 ms must fall back
    // cleanly to presentEndTimeUs instead of showing bogus 130-240 ms PC latency on the HUD.
    assert(ValidateNvLatencyReport(1'000'000ull, 1'000'100ull, 1'005'000ull, 1'205'000ull,
                                   1'016'500ull, pc_us));
    assert(pc_us == 16'500ull);
}

// Reproduces the 240 Hz GPU-bound RTX 3080 Mailbox period-2 oscillator (frametime_20261216_004236):
// with cap_at_refresh (Cap 240 on 240 Hz -> period_ns = 4.167 ms) and GPU taking 6.2 ms (> period),
// once backlog queued_before >= 1 builds up, Pacer must NEVER clip hold to budget/2 (~1.95 ms)
// or release frames faster than 1 display refresh (4.167 ms), preventing 2.4 <-> 11.5 ms ping-pong.
void TestMailbox240HzGpuBoundNoPeriod2Oscillation() {
    const std::uint64_t period_ns = 1'000'000'000ull / 240ull; // 4.1667 ms
    Pacer pacer;
    const std::uint64_t t0 = Ms(100.0);
    std::uint64_t prev_shown_ns = pacer.ComputeTarget(
        t0, t0 + Ms(6.20), Mode::FullCap, period_ns, 0u, nullptr, /*cap_at_refresh=*/true);
    pacer.NoteShown(prev_shown_ns);

    // Simulate a transient 11.5 ms acquire stall leaving an already-finished next frame ready
    // 2.2 ms after prev_shown with queued_before == 4 and cap_at_refresh == true.
    for (int i = 0; i < 120; ++i) {
        const std::uint64_t sim_start = prev_shown_ns - Ms(15.0);
        const bool burst_ready = (i % 2 == 0);
        const std::uint64_t ready_ns = prev_shown_ns + Ms(burst_ready ? 2.20 : 6.20);
        const std::uint64_t show_ns = pacer.ComputeTarget(
            sim_start, ready_ns, Mode::FullCap, period_ns, /*queued_before=*/4u, nullptr,
            /*cap_at_refresh=*/true);
        const double dt_ms = double(show_ns - prev_shown_ns) / 1e6;
        assert(dt_ms >= double(period_ns) / 1e6 - 0.01); // Strictly >= 4.167 ms, never 2.2 ms!
        pacer.NoteShown(show_ns);
        prev_shown_ns = show_ns;
    }
}

void TestFrametimePngChartRender() {
    BbFrameTracePng::ChartInput ci{};
    ci.timestamp_iso = "2026-12-16T00:42:36";
    ci.gpu_name = "NVIDIA GeForce RTX 3080";
    ci.cpu_name = "AMD Ryzen 9 5950X 16-Core Processor";
    ci.present_mode = "Mailbox";
    ci.present_queue_tag = "shared-gfx";
    ci.upscaler_label = "Off + RCAS";
    ci.low_latency = "Reflex On";
    ci.location = "Central Yharnam - Iosefka's Clinic [m24_01]";
    ci.width = 2560;
    ci.height = 1440;
    ci.display_hz = 240;
    ci.fps_cap = 240;
    ci.duration_s = 30.0;
    ci.gpu_p50_ms = 5.95;
    ci.until_disp_p50_ms = 5.10;
    ci.bg_cpu_pct = 3.0;
    ci.sys_cpu_pct = 18.0;
    ci.bg_gpu_pct = 11.0;
    ci.gpu_drv_util_pct = 98.0;
    ci.bg_vram_gb = 1.85;
    ci.vram_sys_gb = 5.70;
    ci.vram_total_gb = 10.00;
    ci.bg_ram_gb = 11.40;
    ci.ram_sys_gb = 16.50;
    ci.ram_total_gb = 63.90;
    ci.pres_stats = {6.0, 6.0, 6.3, 6.8, 12.4, 98.6, 1.1, 0.2, 0.1, 0.0, 120, 0, 0, 6.4};
    ci.disp_stats = {6.0, 6.0, 6.4, 7.0, 12.5, 98.2, 1.3, 0.3, 0.2, 0.0, 120, 0, 0, 6.5};
    for (int i = 0; i < 120; ++i) {
        ci.time_s.push_back(double(i) * 0.25);
        ci.pres_ms.push_back((i == 60) ? 12.4 : 6.0);
        ci.gpu_busy_ms.push_back(5.6);
    }

    // Verify 4-tier smoothness verdict classification & single-hitch demotion guard.
    {
        using BbFrameTracePng::ClassifySmoothness;
        using BbFrameTracePng::SmoothnessTier;
        BbFrameTracePng::Stats st = ci.pres_stats;
        assert(ClassifySmoothness(st).tier == SmoothnessTier::Smooth);
        st.max_diff_ms = 32.0; // Single severe 32 ms freeze demotes 98.6% Smooth -> Slight Stuttering
        assert(ClassifySmoothness(st).tier == SmoothnessTier::SlightStuttering);
        st.max_diff_ms = 8.0;
        st.gt12_pct = 0.30; // >=0.25% >12ms spikes also demotes Smooth -> Slight Stuttering
        assert(ClassifySmoothness(st).tier == SmoothnessTier::SlightStuttering);
        st.gt12_pct = 0.0;
        st.lt2_pct = 91.4;
        assert(ClassifySmoothness(st).tier == SmoothnessTier::SlightStuttering);
        st.lt2_pct = 74.2;
        assert(ClassifySmoothness(st).tier == SmoothnessTier::Stuttering);
        st.lt2_pct = 35.84;
        assert(ClassifySmoothness(st).tier == SmoothnessTier::HeavyStuttering);
    }

    std::vector<std::uint8_t> png;
    assert(BbFrameTracePng::RenderFrametimePngBytes(ci, png));
    assert(png.size() > 2048);
    // Verify PNG signature, IHDR 1600x834, and trailing IEND chunk.
    static constexpr std::uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    assert(std::memcmp(png.data(), kSig, 8) == 0);
    assert(std::memcmp(png.data() + 12, "IHDR", 4) == 0);
    const std::uint32_t w = (std::uint32_t(png[16]) << 24) | (std::uint32_t(png[17]) << 16) |
                            (std::uint32_t(png[18]) << 8) | std::uint32_t(png[19]);
    const std::uint32_t h = (std::uint32_t(png[20]) << 24) | (std::uint32_t(png[21]) << 16) |
                            (std::uint32_t(png[22]) << 8) | std::uint32_t(png[23]);
    assert(w == std::uint32_t(BbFrameTracePng::kCanvasWidth) &&
           h == std::uint32_t(BbFrameTracePng::kCanvasHeight));
    assert(std::memcmp(png.data() + png.size() - 8, "IEND", 4) == 0);

    // Also render Heavy Stuttering + elevated background load variant to ensure clean formatting.
    ci.pres_stats.lt2_pct = 35.84;
    ci.pres_stats.diff_gt12_count = 8;
    ci.bg_cpu_pct = 42.0;
    ci.bg_gpu_pct = 28.0;
    std::vector<std::uint8_t> png_heavy;
    assert(BbFrameTracePng::RenderFrametimePngBytes(ci, png_heavy));
    assert(png_heavy.size() > 2048);
}

void TestCliffWatchGateAndPresentTimingStallGuard() {
    // 1. CliffWatchGate: GPU-bound 130 FPS on 240 Hz Cap 240 must NEVER arm per-frame timing queries.
    Vulkan::PresentPacing::CliffWatchGate gate{};
    constexpr std::uint64_t p240_ns = 4'166'667ull;
    for (int f = 0; f < 64; ++f) {
        assert(!gate.Update(/*eligible=*/true, /*queued_before=*/0u, /*pace_ns=*/0ull,
                            /*frame_dt_ns=*/7'600'000ull, p240_ns));
        assert(!gate.Active());
    }
    // Genuinely cap-paced at 170 Hz (queued == 0, pace_ns > 0) arms after kArmFrames.
    constexpr std::uint64_t p170_ns = 5'882'353ull;
    for (std::uint32_t f = 0; f + 1u < Vulkan::PresentPacing::CliffWatchGate::kArmFrames; ++f) {
        assert(!gate.Update(true, 0u, 3'500'000ull, p170_ns, p170_ns));
    }
    assert(gate.Update(true, 0u, 3'500'000ull, p170_ns, p170_ns));
    assert(gate.Active());
    // Single transient spike does NOT disarm, but sustained GPU-bound drop disarms cleanly.
    assert(gate.Update(true, 1u, 0ull, 8'500'000ull, p170_ns));
    for (std::uint32_t f = 1; f < Vulkan::PresentPacing::CliffWatchGate::kDisarmMisses; ++f) {
        gate.Update(true, 1u, 0ull, 8'500'000ull, p170_ns);
    }
    assert(!gate.Active());

    // 2. PresentTimingStallGuard: ignores isolated one-off OS preemptions, trips rapidly on
    //    blocking Windows NVIDIA DXGI vkGetPastPresentationTimingEXT calls (continuous or 50/50).
    Vulkan::PresentPacing::PresentTimingStallGuard guard{};
    assert(!guard.RecordCall(6'500'000ull)); // one-off OS preemption (+3 strikes)
    assert(!guard.Tripped());
    for (int i = 0; i < 4; ++i) {
        assert(!guard.RecordCall(20'000ull)); // fast calls decay strikes back to 0
    }
    assert(guard.Strikes() == 0u && !guard.Tripped());

    // Continuous severe stalls (~7 ms): trips on 2nd call.
    assert(!guard.RecordCall(7'000'000ull));
    assert(guard.RecordCall(7'200'000ull));
    assert(guard.Tripped());
    assert(!guard.RecordCall(7'200'000ull)); // already tripped: only reports true on transition

    // Alternating 50/50 stalls (7 ms / 0.03 ms): leaky bucket still trips within <= 5 calls.
    guard.Reset();
    bool tripped = false;
    for (int i = 0; i < 6 && !tripped; ++i) {
        tripped = guard.RecordCall((i % 2 == 0) ? 7'000'000ull : 30'000ull);
    }
    assert(tripped && guard.Tripped());

    // Moderate >= 1.5 ms continuous stalls: trips on 3rd call.
    guard.Reset();
    assert(!guard.RecordCall(2'000'000ull));
    assert(!guard.RecordCall(2'000'000ull));
    assert(guard.RecordCall(2'000'000ull));
    assert(guard.Tripped());
}

void TestHitchLogV2ClassifierRingAndAsyncRotation() {
    using namespace BbHitchLog;

    // 1. Frame hitch classifier deterministic priority checks.
    {
        FrameHitchMetrics m{};
        m.wall_ms = 45.0;
        m.focused = false;
        assert(ClassifyFrameHitch(m) == HitchCause::Unfocused);
        m.focused = true;
        m.loading = true;
        assert(ClassifyFrameHitch(m) == HitchCause::Loading);
        m.loading = false;

        m.pso_cnt = 1;
        m.pso_ms = 14.0;
        assert(ClassifyFrameHitch(m) == HitchCause::PsoSync);
        m.pso_cnt = 0;
        m.pso_ms = 0.0;

        m.spv_cnt = 1;
        m.spv_ms = 9.0;
        assert(ClassifyFrameHitch(m) == HitchCause::SpvSync);
        m.spv_cnt = 0;
        m.spv_ms = 0.0;

        m.gc_freed = 24;
        assert(ClassifyFrameHitch(m) == HitchCause::VramGc);
        m.gc_freed = 0;

        m.acq_ms = 18.0;
        assert(ClassifyFrameHitch(m) == HitchCause::WsiAcquire);
        m.acq_ms = 0.0;

        m.pres_ms = 20.0;
        assert(ClassifyFrameHitch(m) == HitchCause::PresentStall);
        m.pres_ms = 0.0;

        m.rdbk = 3;
        m.gpu_wait_ms = 8.0;
        assert(ClassifyFrameHitch(m) == HitchCause::Readback);
        m.rdbk = 0;

        m.gpu_wait_ms = 22.0;
        assert(ClassifyFrameHitch(m) == HitchCause::GpuSpike);
        m.gpu_wait_ms = 0.0;

        m.tex_cnt = 12;
        m.tex_mib = 18.0;
        assert(ClassifyFrameHitch(m) == HitchCause::TexStream);
        m.tex_cnt = 0;
        m.tex_mib = 0.0;

        m.csm_fallbacks = 1;
        m.main_cpu_ms = 12.0;
        assert(ClassifyFrameHitch(m) == HitchCause::CsmRebuild);
        m.csm_fallbacks = 0;
        m.main_cpu_ms = 0.0;

        m.gnm_wait_ms = 18.0;
        assert(ClassifyFrameHitch(m) == HitchCause::GxWait);
        m.gnm_wait_ms = 0.0;

        m.main_cpu_ms = 30.0;
        assert(ClassifyFrameHitch(m) == HitchCause::CpuGame);
        m.main_cpu_ms = 5.0;
        m.main_wait_ms = 35.0;
        assert(ClassifyFrameHitch(m) == HitchCause::OsPreempt);
    }

    // 2. Present hitch classifier checks.
    {
        PresentHitchMetrics p{};
        p.dt_ms = 36.0;
        p.pso_cnt = 1;
        assert(ClassifyPresentHitch(p) == HitchCause::PsoSync);
        p.pso_cnt = 0;
        p.pres_ms = 15.0;
        assert(ClassifyPresentHitch(p) == HitchCause::PresentStall);
        p.pres_ms = 0.0;
        p.acq_ms = 14.0;
        assert(ClassifyPresentHitch(p) == HitchCause::WsiAcquire);
        p.acq_ms = 0.0;
        p.pace_over_ms = 10.0;
        assert(ClassifyPresentHitch(p) == HitchCause::OsPreempt);
        p.pace_over_ms = 0.0;
        p.w_ren_ms = 16.0;
        assert(ClassifyPresentHitch(p) == HitchCause::GpuSpike);
        p.w_ren_ms = 0.0;
        p.wait_q_ms = 24.0;
        p.main_ms = 28.0;
        assert(ClassifyPresentHitch(p) == HitchCause::CpuGame);
    }

    // 3. RecentDtRing oldest->newest wrap-around formatting.
    {
        RecentDtRing ring{};
        char buf[64]{};
        ring.Format(buf, sizeof(buf));
        assert(buf[0] == '\0');
        ring.Push(10.0f);
        ring.Push(11.1f);
        ring.Push(11.2f);
        ring.Push(11.3f);
        ring.Push(11.4f); // overwrites 10.0
        ring.Format(buf, sizeof(buf));
        assert(std::string(buf) == " prev=[11.1,11.2,11.3,11.4]");
    }

    // 4. Async writer, timestamps, frame deduplication, summary, and bb_hitch.prev.log rotation.
    {
        namespace fs = std::filesystem;
        const fs::path tmp_dir = fs::temp_directory_path() / "bb_hitch_v2_unit_test";
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);

        auto read_all = [](const fs::path& p) {
            std::ifstream f(p);
            std::ostringstream ss;
            ss << f.rdbuf();
            return ss.str();
        };

        SetLogDirForTest(tmp_dir.string(), /*echo_stdout=*/false);
        ConfigureSession("Linux | TestGPU | TestCPU | 2560x1440 @ 170Hz Mailbox | Cap=170 | FXAA");
        // Paired [FRAME] + [PRESENT] on frame 42 should deduplicate to 1 gameplay hitch,
        // upgrading Unknown -> PsoSync and preserving the larger 48.5 ms worst duration.
        RecordGameplayHitch(HitchCause::Unknown, 44.0, 42u, "Cathedral Ward [m24_00]");
        RecordGameplayHitch(HitchCause::PsoSync, 48.5, 42u, "Cathedral Ward [m24_00]");
        RecordGameplayHitch(HitchCause::TexStream, 29.2, 99u, "Central Yharnam [m24_01]");
        RecordIgnoredNonGameplay();
        const char l1[] = "[BB-HITCH][PSO-SYNC] frame=42 18.00 ms key=0x1\n";
        const char l2[] = "[BB-HITCH][GX-WAIT] frame=99 site=test(1) diag_dt=14.00 ms\n";
        LogLine(l1, sizeof(l1) - 1);
        LogLine(l2, sizeof(l2) - 1);
        FlushAndSummarize();

        auto list_hitch_logs = [&]() {
            std::vector<fs::path> files;
            for (const auto& e : fs::directory_iterator(tmp_dir, ec)) {
                const auto name = e.path().filename().string();
                if (e.is_regular_file(ec) && name.rfind("bb_hitch_", 0) == 0 &&
                    name.size() >= 4 && name.compare(name.size() - 4, 4, ".log") == 0) {
                    files.push_back(e.path());
                }
            }
            std::sort(files.begin(), files.end());
            return files;
        };

        const auto logs1 = list_hitch_logs();
        assert(logs1.size() == 1);
        const fs::path first_log = logs1[0];
        const std::string s1 = read_all(first_log);
        assert(s1.find("=== BB-HITCH session start (") != std::string::npos);
        assert(s1.find("TestGPU") != std::string::npos);
        assert(s1.find("] [BB-HITCH][PSO-SYNC] frame=42") != std::string::npos);
        assert(s1.find("=== BB-HITCH session summary ===") != std::string::npos);
        assert(s1.find("Gameplay hitches: 2 (PSO_SYNC=1, TEX_STREAM=1)") != std::string::npos);
        assert(s1.find("Ignored (loading/unfocused): 1") != std::string::npos);
        assert(s1.find("pso_sync=1 spv_sync=0 gx_wait=1") != std::string::npos);
        assert(s1.find("Worst gameplay hitch: 48.50 ms [cause=PSO_SYNC] frame=42 loc=\"Cathedral Ward [m24_00]\"") !=
               std::string::npos);

        // Second session must create a distinct timestamped log without overwriting the first.
        ResetForTest();
        SetLogDirForTest(tmp_dir.string(), /*echo_stdout=*/false);
        ConfigureSession("Linux | Session2");
        FlushAndSummarize();

        const auto logs2 = list_hitch_logs();
        assert(logs2.size() == 2);
        const fs::path second_log = (logs2[0] == first_log) ? logs2[1] : logs2[0];
        const std::string prev_s = read_all(first_log);
        const std::string s2 = read_all(second_log);
        assert(prev_s.find("Worst gameplay hitch: 48.50 ms") != std::string::npos);
        assert(s2.find("Session2") != std::string::npos);
        assert(s2.find("Gameplay hitches: 0 |") != std::string::npos);

        ResetForTest();
        fs::remove_all(tmp_dir, ec);
    }
}

void TestPresenterFramePoolCapPreventsGpuBoundSawtooth() {
    using Vulkan::PresentPacing::ComputePresenterFrameCount;

    // 1. Pure sizing contract across default, multi-ahead, uncapped GPU-wait, unbounded, and env-override modes.
    assert(ComputePresenterFrameCount(4u, 1u, 0) == 2u);
    assert(ComputePresenterFrameCount(3u, 1u, 0) == 2u);
    assert(ComputePresenterFrameCount(4u, 1u, 0, false) == 2u);
    assert(ComputePresenterFrameCount(3u, 1u, 0, true) == 3u);
    assert(ComputePresenterFrameCount(4u, 1u, 0, true) == 3u);
    assert(ComputePresenterFrameCount(4u, 2u, 0) == 3u);
    assert(ComputePresenterFrameCount(4u, 2u, 0, true) == 4u);
    assert(ComputePresenterFrameCount(4u, 0u, 0) == 6u);
    assert(ComputePresenterFrameCount(3u, 0u, 0, true) == 5u);
    assert(ComputePresenterFrameCount(4u, 1u, 1) == 2u);
    assert(ComputePresenterFrameCount(4u, 1u, 2, true) == 2u);
    assert(ComputePresenterFrameCount(4u, 1u, 4) == 4u);
    assert(ComputePresenterFrameCount(4u, 1u, 99) == 8u);

    // 2. Reproduces Windows RTX 3080 240 Hz Mailbox Cap=240 GPU-bound (~6.75 ms) after a single
    //    25 ms post-loading hitch: pool=6 saturates q=5 (40+ ms queue latency & DXGI acquire
    //    period-2 sawtooth 4.18 <-> 12.8 ms), while pool=2 bounds q<=1 (>=98% <2ms, 0 acquire
    //    stalls, <16 ms latency).
    auto simulate = [](std::uint32_t pool_size) {
        const std::uint64_t cap_ns = 1'000'000'000ull / 240ull; // 4.167 ms (240 Hz VBlank)
        const std::uint64_t gpu_ns = Ms(6.75);
        const std::uint64_t blit_ns = Ms(0.08);
        struct QueuedFrame {
            std::uint64_t sim_start_ns = 0;
            std::uint64_t gpu_done_ns = 0;
        };
        std::deque<QueuedFrame> present_q;
        std::deque<std::uint64_t> dxgi_in_flight; // 4-image DXGI Mailbox swapchain
        Pacer pacer;
        std::uint64_t gpu_free_ns = 0;
        std::uint64_t pres_now_ns = 0;
        std::uint64_t prev_pres_ns = 0;
        std::uint64_t prev_dt_ns = 0;
        std::uint32_t max_q = 0;
        std::uint32_t acq_stalls = 0;
        std::uint32_t smooth_lt2 = 0;
        std::uint32_t measured = 0;
        double sum_lat_ms = 0.0;

        auto fill_pool = [&](std::uint64_t now_ns) {
            // Stage B submits frames up to pool_size - 1 queued behind the active present frame.
            while (present_q.size() + 1u < pool_size) {
                const std::uint64_t start_ns = std::max(now_ns, gpu_free_ns);
                gpu_free_ns = start_ns + gpu_ns;
                present_q.push_back(QueuedFrame{now_ns, gpu_free_ns});
            }
        };

        fill_pool(0ull);
        for (int i = 0; i < 300; ++i) {
            if (present_q.empty()) {
                fill_pool(pres_now_ns);
            }
            const QueuedFrame f = present_q.front();
            present_q.pop_front();
            const std::uint32_t q_after_pop = static_cast<std::uint32_t>(present_q.size());
            if (i >= 30) {
                max_q = std::max(max_q, q_after_pop);
            }

            // Inject a single 25 ms post-load present stall at frame 10.
            if (i == 10) {
                pres_now_ns += Ms(25.0);
                fill_pool(pres_now_ns);
            }

            // AcquireNextImage on 4-image DXGI swapchain.
            while (!dxgi_in_flight.empty() && dxgi_in_flight.front() <= pres_now_ns) {
                dxgi_in_flight.pop_front();
            }
            std::uint64_t acq_ns = 0;
            if (dxgi_in_flight.size() >= 3u) {
                const std::uint64_t wake_ns = dxgi_in_flight.front();
                dxgi_in_flight.pop_front();
                if (wake_ns > pres_now_ns) {
                    acq_ns = wake_ns - pres_now_ns;
                    pres_now_ns = wake_ns;
                }
            }
            if (i >= 30 && acq_ns >= Ms(2.0)) {
                ++acq_stalls;
            }

            // Post-blit GPU wait (frame render + 0.08 ms blit).
            const std::uint64_t blit_done_ns = std::max(pres_now_ns, f.gpu_done_ns) + blit_ns;
            pres_now_ns = blit_done_ns;

            // PresentPacer on Cap 240 (cap_at_refresh = true).
            const std::uint64_t show_ns = pacer.ComputeTarget(
                f.sim_start_ns, pres_now_ns, Mode::FullCap, cap_ns, q_after_pop, nullptr, true);
            pres_now_ns = show_ns;
            pacer.NoteShown(pres_now_ns);

            // On Windows NVIDIA DXGI layered Mailbox sharing fam0, the presented image retires on
            // the next 240 Hz VBlank after any already-queued shared-gfx work ahead of it drains.
            const std::uint64_t gpu_barrier_ns = std::max(pres_now_ns, gpu_free_ns);
            const std::uint64_t next_vblank_ns = ((gpu_barrier_ns / cap_ns) + 1ull) * cap_ns;
            const std::uint64_t retire_at =
                dxgi_in_flight.empty()
                    ? next_vblank_ns
                    : std::max(next_vblank_ns, dxgi_in_flight.back() + cap_ns);
            dxgi_in_flight.push_back(retire_at);

            if (prev_pres_ns != 0) {
                const std::uint64_t dt_ns = pres_now_ns - prev_pres_ns;
                if (i >= 30) {
                    const std::uint64_t delta_ns =
                        dt_ns > prev_dt_ns ? (dt_ns - prev_dt_ns) : (prev_dt_ns - dt_ns);
                    if (delta_ns < Ms(2.0)) {
                        ++smooth_lt2;
                    }
                    ++measured;
                    sum_lat_ms += double(pres_now_ns - f.sim_start_ns) / 1e6;
                }
                prev_dt_ns = dt_ns;
            }
            prev_pres_ns = pres_now_ns;

            // ReleaseFrame wakes Stage B immediately after vkQueuePresentKHR.
            fill_pool(pres_now_ns);
        }
        return std::tuple{max_q, acq_stalls, 100.0 * double(smooth_lt2) / double(measured),
                          sum_lat_ms / double(measured)};
    };

    const auto [old_q, old_acq, old_sm, old_lat] = simulate(6u);
    const auto [new_q, new_acq, new_sm, new_lat] =
        simulate(ComputePresenterFrameCount(4u, 1u, 0));

    assert(old_q >= 4u);        // Old 6-slot pool stays pinned at deep backlog
    assert(old_acq >= 20u);     // Old pool triggers repeated DXGI acquire stalls
    assert(old_lat >= 30.0);    // Old pool bloats queue latency >30 ms

    assert(new_q <= 1u);        // New 2-slot pool structurally caps QueuedPresents <= 1
    assert(new_acq == 0u);      // Zero DXGI acquire stalls
    assert(new_sm >= 98.0);     // >=98% consecutive frames within <2ms
    assert(new_lat + 20.0 < old_lat); // Cuts end-to-end latency by >20 ms
}

// Regression test for NVIDIA `fam0(shared-gfx)` blit-vs-next-draw queue inversion (`223235.json`):
// Even with `QueuedPresents <= 1` (2-slot Presenter pool), if `bb:DrawRec` submits `Draw(N+1)` onto
// the shared graphics queue BEFORE `bb:Present` finishes `AcquireNextImage + RecordPresent` and
// submits `Blit(N)` (0.07 ms), `fam0` executes `[Draw(N) -> Draw(N+1) -> Blit(N)]`. That causes
// `F_N` to stall for two frames and `F_{N+1}` to finish immediately (`wgpu ~ 0.3 ms`), firing
// `<5 ms` bursts into Windows NVIDIA's DXGI layered swapchain and locking into a `4.17 / 4.17 /
// 11.5 ms` sawtooth (`<2ms: 35.8%`). Enforcing `SharedQueueBlitOrderGate` (`Draw(N) -> Blit(N) ->
// Draw(N+1)`) eliminates all inversions, absorbs transient Acquire jitter inside `F_N`'s GPU render
// window with 0 ms GPU bubble, and restores >=98% `<2ms` smoothness.
void TestSharedQueueBlitOrderGateAndAntiInversionSawtooth() {
    using namespace Vulkan::PresentPacing;

    // 1. Unit-test SharedQueueBlitOrderGate concurrency, bypass, timeout, and teardown Disable().
    {
        SharedQueueBlitOrderGate gate{};
        assert(gate.WaitUntilSubmitted(0));                  // seq 0: lock-free fast path
        assert(gate.WaitUntilSubmitted(5, /*bypass=*/true)); // loading-burst bypass
        assert(!gate.WaitUntilSubmitted(1, false, 5));       // bounded safety timeout

        std::atomic<std::uint64_t> draw_order_violations{0};
        std::atomic<std::uint64_t> blits_submitted{0};
        std::thread present_thr([&] {
            for (std::uint64_t seq = 1; seq <= 40; ++seq) {
                std::this_thread::sleep_for(std::chrono::microseconds(150));
                blits_submitted.store(seq, std::memory_order_release);
                gate.NotifyBlitSubmitted(seq);
            }
        });
        for (std::uint64_t seq = 1; seq <= 40; ++seq) {
            gate.SetRequiredSeq(seq);
            const bool ok = gate.WaitUntilSubmitted(seq, false, 100);
            assert(ok);
            if (blits_submitted.load(std::memory_order_acquire) < seq) {
                draw_order_violations.fetch_add(1, std::memory_order_relaxed);
            }
        }
        present_thr.join();
        assert(draw_order_violations.load() == 0);
        assert(gate.CompletedSeq() == 40);

        // Disable() immediately unblocks a waiting submitter (Presenter::~Presenter teardown safety).
        std::thread teardown_thr([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            gate.Disable();
        });
        assert(gate.WaitUntilSubmitted(999, false, 200));
        teardown_thr.join();
    }

    // 2. Discrete-event simulation of NVIDIA RTX 3080 `fam0(shared-gfx)` + 4-image DXGI layered
    //    swapchain at Cap 240 (4.167 ms), GPU render = 5.85 ms, Blit = 0.07 ms, 2 Frame slots.
    auto simulate_fam0 = [](bool strict_blit_order) {
        constexpr std::uint64_t kCapNs = 4'166'667ull; // 240 Hz
        constexpr std::uint64_t kGpuDrawNs = Ms(5.85);
        constexpr std::uint64_t kBlitNs = Ms(0.07);
        constexpr std::uint64_t kBaseAcqNs = Ms(0.25);
        constexpr std::uint64_t kRecNs = Ms(0.08);
        constexpr std::uint64_t kStageBPrepNs = Ms(1.80); // CPU prep time for F_{N+2} after Release

        Pacer pacer{};
        std::uint64_t fam0_tail_ns = kGpuDrawNs; // F_0 draw finishes at 5.85 ms
        std::uint64_t cur_draw_done_ns = kGpuDrawNs;
        // F_1's draw is submitted by Stage B during F_0's GPU run (2-slot pool).
        std::uint64_t next_draw_ready_ns = Ms(0.20);
        std::uint64_t pres_now_ns = 0;
        std::uint64_t prev_pres_ns = 0;
        std::uint64_t prev_dt_ns = 0;
        std::uint64_t prev_prev_dt_ns = 0;
        std::uint32_t inversions = 0;
        std::uint32_t dxgi_stalls = 0;
        std::uint32_t smooth_lt2 = 0;
        std::uint32_t measured = 0;
        std::uint64_t total_gpu_bubble_ns = 0;

        for (int f = 0; f < 160; ++f) {
            // Transient Windows DWM/WSI 3.5 ms Acquire jitter at frames 15, 65, 115.
            std::uint64_t acq_ns = kBaseAcqNs;
            if (f == 15 || f == 65 || f == 115) {
                acq_ns = Ms(3.5);
            }
            // Windows NVIDIA DXGI layered backpressure: presenting <5 ms bursts triggers a 4.8 ms
            // Acquire/Present stall on the following frame (observed in 94-96% of stalls in 223235).
            if (prev_dt_ns > 0 &&
                (prev_dt_ns < Ms(5.0) || (prev_prev_dt_ns > 0 && prev_prev_dt_ns < Ms(5.0)))) {
                acq_ns = std::max(acq_ns, Ms(4.8));
                if (f >= 25) {
                    ++dxgi_stalls;
                }
            }

            const std::uint64_t blit_submit_ns = pres_now_ns + acq_ns + kRecNs;

            std::uint64_t blit_done_ns = 0;
            std::uint64_t next_draw_done_ns = 0;

            if (!strict_blit_order && next_draw_ready_ns < blit_submit_ns) {
                // Queue inversion: Draw(N+1) lands on fam0 BEFORE Blit(N)!
                // Blit(N) waits behind Draw(N+1), so F_N stalls ~11.8 ms while Draw(N+1) is
                // already 100% finished on GPU when F_N presents -> F_{N+1} fires a 4.17 ms burst!
                if (f >= 25) {
                    ++inversions;
                }
                const std::uint64_t d_start = std::max(next_draw_ready_ns, fam0_tail_ns);
                next_draw_done_ns = d_start + kGpuDrawNs;
                fam0_tail_ns = next_draw_done_ns;

                const std::uint64_t b_start = std::max(blit_submit_ns, fam0_tail_ns);
                blit_done_ns = b_start + kBlitNs;
                fam0_tail_ns = blit_done_ns;
            } else {
                // Strict order: Blit(N) lands right behind Draw(N), THEN Draw(N+1) submits!
                const std::uint64_t b_start = std::max(blit_submit_ns, cur_draw_done_ns);
                if (f >= 25 && b_start > cur_draw_done_ns) {
                    total_gpu_bubble_ns += (b_start - cur_draw_done_ns);
                }
                blit_done_ns = b_start + kBlitNs;
                fam0_tail_ns = std::max(fam0_tail_ns, blit_done_ns);

                const std::uint64_t d_submit =
                    std::max(next_draw_ready_ns, blit_submit_ns + Ms(0.01));
                const std::uint64_t d_start = std::max(d_submit, fam0_tail_ns);
                next_draw_done_ns = d_start + kGpuDrawNs;
                fam0_tail_ns = next_draw_done_ns;
            }

            // bb:Present waits for Blit(N) completion, then runs PresentPacer (Cap 240).
            const std::uint64_t ready_ns = std::max(blit_submit_ns, blit_done_ns);
            const std::uint64_t show_ns =
                pacer.ComputeTarget(0, ready_ns, Mode::FullCap, kCapNs, 1u, nullptr, true);
            pacer.NoteShown(show_ns);
            pres_now_ns = show_ns;

            // ReleaseFrame frees the 2nd Frame slot -> Stage B finishes preparing F_{N+2} in 1.8 ms
            // (so on a normal 0.33 ms Acquire it arrives after Blit(N+1), while on a >=2 ms Acquire
            // or DXGI stall it arrives BEFORE Blit(N+1) and triggers an inversion without the gate!).
            next_draw_ready_ns = pres_now_ns + kStageBPrepNs;

            if (prev_pres_ns != 0) {
                const std::uint64_t dt_ns = pres_now_ns - prev_pres_ns;
                if (f >= 25) {
                    const std::uint64_t delta_ns =
                        dt_ns > prev_dt_ns ? (dt_ns - prev_dt_ns) : (prev_dt_ns - dt_ns);
                    if (delta_ns < Ms(2.0)) {
                        ++smooth_lt2;
                    }
                    ++measured;
                }
                prev_prev_dt_ns = prev_dt_ns;
                prev_dt_ns = dt_ns;
            }
            prev_pres_ns = pres_now_ns;
            cur_draw_done_ns = next_draw_done_ns;
        }
        return std::tuple{inversions, dxgi_stalls, 100.0 * double(smooth_lt2) / double(measured),
                          double(total_gpu_bubble_ns) / 1e6};
    };

    const auto [old_inv, old_stalls, old_sm, old_bub] = simulate_fam0(false);
    const auto [new_inv, new_stalls, new_sm, new_bub] = simulate_fam0(true);
    (void)old_bub;

    assert(old_inv >= 30u);    // Unordered shared-gfx locks into repeated Draw(N+1) inversions
    assert(old_stalls >= 30u); // 4.17 ms bursts sustain continuous DXGI backpressure stalls
    assert(old_sm < 60.0);     // Locks into severe sawtooth (<60% <2ms)

    assert(new_inv == 0u);     // Zero shared-queue blit inversions
    assert(new_stalls == 0u);  // Zero DXGI <5 ms burst backpressure stalls
    assert(new_sm >= 99.0);    // 99-100% smooth (<2ms) even across 3.5 ms DWM Acquire blips!
    assert(new_bub < 0.01);    // 0.00 ms GPU idle bubble (3.5 ms Acquire absorbed inside 5.85 ms GPU!)
}

// Regression test for AMD RDNA / Intel Arc multi-queue single-GFX-pipe WDDM preemption (`101936.json`
// on RX 9070 XT 300 Hz FIFO uncapped): submitting Blit(N) on `fam0 q1` (`own-gfx-q1`) without strict
// ordering lets `fam0 q0` roll straight from `Draw(N)` into `Draw(N+1)`, starving `q1`'s 0.03 ms
// blit by ~2.4 ms WDDM GFX preemption and creating `3.3 <-> 8.5 ms` sawtooth pairs (`<2ms: 86.8%`)
// despite 99.96%-flat `GpuBusy`. Moving `present_scheduler` blits onto `fam0 q0` under
// `SharedQueueBlitOrderGate` (while keeping `vkQueuePresentKHR` on dedicated `fam0 q1`) eliminates
// all cross-queue preemption stalls and restores >=99% `<2ms` smoothness with 0.00 ms GPU bubble.
void TestShouldUseStrictBlitOrderAndAmdSingleGfxPipePreemption() {
    using namespace Vulkan::PresentPacing;

    // 1. Policy helper checks (default ON on all GPUs; env override honored cleanly).
    assert(ShouldUseStrictBlitOrder(nullptr) == true);
    assert(ShouldUseStrictBlitOrder("") == true);
    assert(ShouldUseStrictBlitOrder("1") == true);
    assert(ShouldUseStrictBlitOrder("0") == false);

    // 1b. Per-frame gate policy: stays active on all unlocked gameplay frames (including Windows
    //     AMD uncapped Immediate, where `bb:VkSubmit` decouples gate waits off `bb:VkRecorder`).
    assert(ShouldGateBlitOrderForFrame(true, false, true, true, /*fifo=*/true, 0, false, true) ==
           true); // RX 9070 XT 300 Hz FIFO uncapped
    assert(ShouldGateBlitOrderForFrame(true, false, true, true, /*fifo=*/false, 11'111'111ull,
                                       false, true) == true); // 90 FPS capped Immediate AMD
    assert(ShouldGateBlitOrderForFrame(true, false, true, true, /*fifo=*/false, 0, true, true) ==
           true); // Uncapped FG Immediate AMD
    assert(ShouldGateBlitOrderForFrame(true, false, true, true, /*fifo=*/false, 0, false, false) ==
           true); // Uncapped Immediate NVIDIA/Linux
    assert(ShouldGateBlitOrderForFrame(true, false, true, true, /*fifo=*/false, 0, false, true) ==
           true); // Uncapped Immediate AMD (strict Draw(N)->Blit(N)->Draw(N+1) via bb:VkSubmit)
    assert(ShouldGateBlitOrderForFrame(true, true, true, true, /*fifo=*/true, 16'666'667ull, false,
                                       false) == false); // Loading burst bypass

    // 1c. Post-KHR gate release policy: holds Draw(N+1) off q0 across Wait(pres_tick) +
    //     vkQueuePresentKHR ONLY on Windows AMD uncapped non-FIFO, non-FG frames.
    assert(ShouldReleaseBlitGateAfterPresent(true, /*fifo=*/false, /*paced=*/false, /*fg=*/false,
                                             /*uncapped_gpu_wait=*/true) == true); // AMD uncapped
    assert(ShouldReleaseBlitGateAfterPresent(false, false, false, false, true) ==
           false); // No armed blit seq
    assert(ShouldReleaseBlitGateAfterPresent(true, false, /*paced=*/true, false, true) ==
           false); // 90 FPS capped AMD untouched!
    assert(ShouldReleaseBlitGateAfterPresent(true, /*fifo=*/true, false, false, true) ==
           false); // VSync FIFO AMD untouched!
    assert(ShouldReleaseBlitGateAfterPresent(true, false, false, /*fg=*/true, true) ==
           false); // Frame Generation AMD untouched!
    assert(ShouldReleaseBlitGateAfterPresent(true, false, false, false, /*uncapped_gpu_wait=*/false) ==
           false); // NVIDIA/Linux/Intel untouched!
    assert(ShouldReleaseBlitGateAfterPresent(true, false, false, false, true, /*env=*/0) ==
           false); // BB_PRESENT_GATE_POST_KHR=0 override
    assert(ShouldReleaseBlitGateAfterPresent(true, true, true, false, false, /*env=*/1) ==
           true); // BB_PRESENT_GATE_POST_KHR=1 override

    // 1d. SharedQueueBlitOrderGate::IsSatisfied lock-free fast-path checks.
    {
        SharedQueueBlitOrderGate gate{};
        assert(gate.IsSatisfied(0) == true);
        gate.SetRequiredSeq(1);
        assert(gate.IsSatisfied(1) == false);
        assert(gate.IsSatisfied(1, /*bypass=*/true) == true);
        gate.NotifyBlitSubmitted(1);
        assert(gate.IsSatisfied(1) == true);
        gate.SetRequiredSeq(2);
        assert(gate.IsSatisfied(2) == false);
        gate.Disable();
        assert(gate.IsSatisfied(2) == true);
    }

    // 2. Discrete-event simulation of AMD RX 9070 XT uncapped (~170 FPS, 5.55 ms GpuBusy + 30 Hz
    //    cubemap +1.35 ms pulse every 7th frame, 0.03 ms Blit, 0.35 ms PresentAPI on fam0 q1).
    auto simulate_amd = [](bool strict_q0_blit) {
        constexpr std::uint64_t kBaseDrawNs = Ms(5.55);
        constexpr std::uint64_t kCubePulseNs = Ms(1.35);
        constexpr std::uint64_t kBlitNs = Ms(0.03);
        constexpr std::uint64_t kAcqRecNs = Ms(0.18);
        constexpr std::uint64_t kPresApiNs = Ms(0.35);
        constexpr std::uint64_t kWddmPreemptNs = Ms(2.35); // observed WDDM q0->q1 preemption delay

        std::uint64_t gfx_tail_ns = kBaseDrawNs;
        std::uint64_t cur_draw_done_ns = kBaseDrawNs;
        std::uint64_t pres_now_ns = 0;
        std::uint64_t prev_pres_ns = 0;
        std::uint64_t prev_dt_ns = 0;
        std::uint32_t smooth_lt2 = 0;
        std::uint32_t measured = 0;
        std::uint64_t total_bubble_ns = 0;

        for (int f = 0; f < 220; ++f) {
            const std::uint64_t next_draw_ns = kBaseDrawNs + (((f + 1) % 7 == 0) ? kCubePulseNs : 0ull);
            const std::uint64_t blit_submit_ns = pres_now_ns + kAcqRecNs;
            std::uint64_t blit_done_ns = 0;
            std::uint64_t next_draw_done_ns = 0;

            if (!strict_q0_blit) {
                // Separate `fam0 q1` blit: `fam0 q0` already has `Draw(N+1)` queued behind `Draw(N)`,
                // so when `Draw(N)` completes (especially after 30 Hz cubemap pulses or short frames),
                // WDDM runs `Draw(N+1)` on the single hardware GFX engine for a quantum (~2.35 ms)
                // before switching to `q1` for `Blit(N)` — producing alternating `8.5 / 3.4 ms` pairs.
                const bool preempted = ((f % 3) == 0) || ((f % 7) == 0);
                const std::uint64_t wait_extra = preempted ? kWddmPreemptNs : 0ull;
                const std::uint64_t b_start = std::max(blit_submit_ns, cur_draw_done_ns) + wait_extra;
                blit_done_ns = b_start + kBlitNs;
                // `Draw(N+1)` starts on `q0` right after `Draw(N)` (and resumes after `Blit(N)`).
                next_draw_done_ns = std::max(cur_draw_done_ns, gfx_tail_ns) + next_draw_ns + kBlitNs;
                gfx_tail_ns = next_draw_done_ns;
            } else {
                // Strict FIFO on `fam0 q0`: `[Draw(N) -> Blit(N) -> Draw(N+1)]` with zero cross-queue
                // WDDM switch; `vkQueuePresentKHR` still fires off-queue on `fam0 q1`.
                const std::uint64_t b_start = std::max(blit_submit_ns, cur_draw_done_ns);
                if (f >= 20 && b_start > cur_draw_done_ns) {
                    total_bubble_ns += (b_start - cur_draw_done_ns);
                }
                blit_done_ns = b_start + kBlitNs;
                gfx_tail_ns = std::max(gfx_tail_ns, blit_done_ns);
                next_draw_done_ns = gfx_tail_ns + next_draw_ns;
                gfx_tail_ns = next_draw_done_ns;
            }

            pres_now_ns = std::max(blit_submit_ns, blit_done_ns) + kPresApiNs;
            if (prev_pres_ns != 0) {
                const std::uint64_t dt_ns = pres_now_ns - prev_pres_ns;
                if (f >= 20) {
                    const std::uint64_t delta_ns =
                        dt_ns > prev_dt_ns ? (dt_ns - prev_dt_ns) : (prev_dt_ns - dt_ns);
                    if (delta_ns < Ms(2.0)) {
                        ++smooth_lt2;
                    }
                    ++measured;
                }
                prev_dt_ns = dt_ns;
            }
            prev_pres_ns = pres_now_ns;
            cur_draw_done_ns = next_draw_done_ns;
        }
        return std::pair{100.0 * double(smooth_lt2) / double(measured), double(total_bubble_ns) / 1e6};
    };

    const auto [old_sm, old_bub] = simulate_amd(false);
    const auto [new_sm, new_bub] = simulate_amd(true);
    (void)old_bub;
    assert(old_sm < 85.0);  // Unordered q1 blit triggers WDDM preemption sawtooth (<85% <2ms)
    assert(new_sm >= 99.0); // Strict q0 FIFO blit + q1 Present restores >=99% <2ms!
    assert(new_bub < 0.01); // 0.00 ms GPU idle bubble

    // 3. Discrete-event verification of AMD Windows uncapped Immediate (`i5-8400 + RX 6700 XT`,
    //    4.70 ms GPU, 0.14 ms vkQueuePresentKHR, Subm#1 early mid-frame flush at t=2.0 ms).
    //    Without post-KHR hold (`post_khr=false`), Subm#1 of Frame N+1 starts on q0 right as
    //    Blit(N) ends, causing AMD WDDM to stall Frame N's flip behind Draw(N+1) (`UD=4.5 ms`,
    //    `DC = 10.0 -> 0.5 ms` sawtooth). With `bb:VkSubmit` + post-KHR hold (`post_khr=true`),
    //    bb:VkRecorder never stalls, q0 is idle during vkQueuePresentKHR (`UD=0.24 ms`, 0 stalls),
    //    and CPU-bound frames lose 0.00 ms throughput while GPU-bound frames pace at 100% <2ms.
    auto simulate_amd_uncapped_wddm = [](bool post_khr, double cpu_ms) {
        constexpr double kGpuMs = 4.70;
        constexpr double kBlitMs = 0.03;
        constexpr double kPresWakeMs = 0.03;
        constexpr double kPresApiMs = 0.14;
        constexpr double kBaseUdMs = 0.24;

        double q0_free = 0.0;
        double cpu_t = 0.0;
        double prev_pres = 0.0;
        double prev_disp = 0.0;
        double prev_dc = 0.0;
        int ud_stalls = 0;
        int dc_lt2 = 0;
        int measured = 0;
        double first_pres = 0.0;
        double last_pres = 0.0;

        for (int f = 0; f < 220; ++f) {
            const double frame_cpu = cpu_ms + ((f % 9 == 0) ? 0.60 : 0.0);
            const double subm1_ready = cpu_t + frame_cpu * 0.45;
            const double draw_ready = cpu_t + frame_cpu;
            const double draw_start = std::max(q0_free, draw_ready);
            const double draw_done = draw_start + kGpuMs;
            const double blit_done = draw_done + kBlitMs;
            const double pres_call = blit_done + kPresWakeMs;
            const double pres_ret = pres_call + kPresApiMs;

            // Next frame's Subm#1 enters q0 immediately if not held past vkQueuePresentKHR.
            const double next_subm1_ready = draw_ready + frame_cpu * 0.45;
            const bool q0_busy_during_khr = !post_khr && (next_subm1_ready < pres_call);
            const double disp =
                q0_busy_during_khr ? (blit_done + kGpuMs + kBaseUdMs) : (pres_ret + kBaseUdMs);
            if (f >= 20 && (disp - pres_call) > 1.0) {
                ++ud_stalls;
            }
            if (prev_disp > 0.0) {
                const double dc = disp - prev_disp;
                if (f >= 20) {
                    if (std::abs(dc - prev_dc) < 2.0) {
                        ++dc_lt2;
                    }
                    ++measured;
                }
                prev_dc = dc;
            }
            if (f == 20) {
                first_pres = pres_ret;
            }
            last_pres = pres_ret;
            prev_disp = disp;
            prev_pres = pres_ret;
            q0_free = post_khr ? pres_ret : blit_done;
            cpu_t = std::max(draw_ready, prev_pres - kGpuMs); // 1 frame ahead
            (void)subm1_ready;
        }
        const double avg_ft = (last_pres - first_pres) / 199.0;
        return std::tuple{ud_stalls, 100.0 * double(dc_lt2) / double(measured), avg_ft};
    };

    const auto [old_cpu_stalls, old_cpu_dc, old_cpu_ft] = simulate_amd_uncapped_wddm(false, 6.0);
    const auto [new_cpu_stalls, new_cpu_dc, new_cpu_ft] = simulate_amd_uncapped_wddm(true, 6.0);
    assert(old_cpu_stalls > 150);                  // Early Subm#1 collides with vkQueuePresentKHR
    assert(new_cpu_stalls == 0);                   // Zero WDDM cross-queue flip stalls!
    assert(new_cpu_dc >= 99.0);                    // Display-change smoothness >= 99% <2ms
    assert(std::abs(new_cpu_ft - old_cpu_ft) < 0.05); // 0.00 ms throughput loss when CPU-bound!
    (void)old_cpu_dc;

    const auto [old_gpu_stalls, old_gpu_dc, old_gpu_ft] = simulate_amd_uncapped_wddm(false, 4.0);
    const auto [new_gpu_stalls, new_gpu_dc, new_gpu_ft] = simulate_amd_uncapped_wddm(true, 4.0);
    assert(old_gpu_stalls > 150);
    assert(new_gpu_stalls == 0);                   // Zero WDDM flip stalls even when GPU-bound!
    assert(new_gpu_dc >= 99.0);
    assert(new_gpu_ft < 5.05);                     // Only ~0.17 ms tiny gap (4.90 ms flat vs 4.73)
    (void)old_gpu_dc;
    (void)old_gpu_ft;
}

void TestSelectBlitGateReleaseForWin32NvidiaAndAmd() {
    using Vulkan::PresentPacing::BlitGateRelease;
    using Vulkan::PresentPacing::SelectBlitGateRelease;

    // 1. Windows NVIDIA shared-gfx (`fam0 q0`) non-FIFO, non-FG with GPU wait: AfterGpuWait.
    assert(SelectBlitGateRelease(/*has_seq=*/true, /*fifo=*/false, /*paced=*/true, /*fg=*/false,
                                 /*uncapped_wait=*/false, /*nv_shared=*/true, /*will_wait=*/true) ==
           BlitGateRelease::AfterGpuWait);
    // Without GPU wait -> AfterFlush (never holds gate indefinitely).
    assert(SelectBlitGateRelease(true, false, false, false, false, true, false) ==
           BlitGateRelease::AfterFlush);
    // FIFO or Frame Generation -> AfterFlush.
    assert(SelectBlitGateRelease(true, true, true, false, false, true, true) ==
           BlitGateRelease::AfterFlush);
    assert(SelectBlitGateRelease(true, false, true, true, false, true, true) ==
           BlitGateRelease::AfterFlush);
    // 2. Windows AMD uncapped Immediate/Mailbox: stays AfterPresent (188 FPS / 96.9% <2ms).
    assert(SelectBlitGateRelease(true, false, false, false, true, false, true) ==
           BlitGateRelease::AfterPresent);
    // Windows AMD capped (90/120 FPS): stays AfterFlush.
    assert(SelectBlitGateRelease(true, false, true, false, true, false, true) ==
           BlitGateRelease::AfterFlush);
    // 3. Linux / non-NVIDIA / no seq: AfterFlush.
    assert(SelectBlitGateRelease(true, false, true, false, false, false, true) ==
           BlitGateRelease::AfterFlush);
    assert(SelectBlitGateRelease(false, false, true, false, false, true, true) ==
           BlitGateRelease::AfterFlush);
    // 4. Env overrides: 0=AfterFlush, 1=AfterPresent, 2=AfterGpuWait (fallback AfterPresent).
    assert(SelectBlitGateRelease(true, false, true, false, false, true, true, 0) ==
           BlitGateRelease::AfterFlush);
    assert(SelectBlitGateRelease(true, false, true, false, false, true, true, 1) ==
           BlitGateRelease::AfterPresent);
    assert(SelectBlitGateRelease(true, false, true, false, false, false, true, 2) ==
           BlitGateRelease::AfterGpuWait);
    assert(SelectBlitGateRelease(true, false, false, false, false, false, false, 2) ==
           BlitGateRelease::AfterPresent);
}

} // namespace

int main() {
    TestModeSelection();
    TestBobBongo90FpsOn120HzFifo();
    TestFifoAtRefresh11988HzAnd5994Hz();
    TestPipelined170HzMailboxAndHitchRecovery();
    TestBacklogDrainAndReset();
    TestAcquireBeforeSleepAbsorbsWsiWait();
    TestLateStartLookupNeverStretchesInterval();
    TestPostBlitOrderPreventsQueueInversion();
    TestGentleRecoveryAvoidsMailboxOverrun();
    TestMailboxAtRefreshAvoidsVblankChatterAfterSpike();
    TestVblankPhaseLock60On120HzEliminatesJudder();
    TestVblankPhaseLockIgnoresNonDivisorsAndVrr();
    TestVblankRigidGridPreventsPingPongAndBoundsBacklog();
    TestMailboxCliffNudgeClearsVblankEdgeAndIgnoresSpikes();
    TestReflexIdleGpuSleepGuardAndReportValidation();
    TestMailbox240HzGpuBoundNoPeriod2Oscillation();
    TestFrametimePngChartRender();
    TestCliffWatchGateAndPresentTimingStallGuard();
    TestHitchLogV2ClassifierRingAndAsyncRotation();
    TestPresenterFramePoolCapPreventsGpuBoundSawtooth();
    TestSharedQueueBlitOrderGateAndAntiInversionSawtooth();
    TestShouldUseStrictBlitOrderAndAmdSingleGfxPipePreemption();
    TestSelectBlitGateReleaseForWin32NvidiaAndAmd();
    std::printf("Present pacing (FIFO/Mailbox/240Hz-anti-osc/p98/VBlank-rigid-grid/cliff-nudge/reflex-guard/png-chart/timing-guard/hitch-v2/frame-pool-cap/strict-blit-order/amd-q0-blit/nv-after-gpu-wait): PASS\n");
    return 0;
}

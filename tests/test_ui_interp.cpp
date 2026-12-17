// SPDX-License-Identifier: GPL-2.0-or-later
// Unit tests for BbUiInterp: high-FPS Scaleform GFx sub-frame UI interpolation &
// FPS-invariant HUD HP/Stamina/Boss damage-delay bar stepping.

#include "bbport_ui_interp.h"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include <thread>
#include <vector>

namespace {

using namespace BbUiInterp;

SfMatrix2F MakeTranslatePx(float tx_px, float ty_px, float sx = 1.0f, float sy = 1.0f) {
    SfMatrix2F m{};
    m.m[0][0] = sx;
    m.m[0][1] = 0.0f;
    m.m[0][2] = 0.0f;
    m.m[0][3] = tx_px * 20.0f; // twips
    m.m[1][0] = 0.0f;
    m.m[1][1] = sy;
    m.m[1][2] = 0.0f;
    m.m[1][3] = ty_px * 20.0f;
    return m;
}

SfMatrix2F MakeRotate(float radians, float tx_px = 0.0f, float ty_px = 0.0f, float scale = 1.0f) {
    const float c = std::cos(radians) * scale;
    const float s = std::sin(radians) * scale;
    SfMatrix2F m{};
    m.m[0][0] = c;
    m.m[0][1] = -s;
    m.m[0][3] = tx_px * 20.0f;
    m.m[1][0] = s;
    m.m[1][1] = c;
    m.m[1][3] = ty_px * 20.0f;
    return m;
}

SfCxform MakeAlpha(float a) {
    SfCxform c{};
    c.m[0][3] = a;
    return c;
}

// 1. Escape menu (ingametop.gfx) FadeIn -> Loop -> FadeOut at 170 FPS.
void TestIngameTopTrajectory170Fps() {
    // Exact keyframes extracted from ingametop.gfx: F2..F8 (FadeIn), F8..F11 (Loop), F12..F18 (FadeOut).
    const float key_tx[] = {
        -20.00f, -16.65f, -13.35f, -10.00f, -6.65f, -3.35f, 0.00f, // F2..F8 FadeIn
        0.00f,   0.00f,   0.00f,   0.00f,                          // F9..F12 Loop hold
        -3.35f,  -6.65f,  -10.00f, -13.35f, -16.65f, -20.00f       // F13..F18 FadeOut
    };
    const float key_a[] = {
        0.000f, 0.168f, 0.332f, 0.500f, 0.668f, 0.832f, 1.000f,
        1.000f, 1.000f, 1.000f, 1.000f,
        0.832f, 0.668f, 0.500f, 0.332f, 0.168f, 0.000f
    };

    constexpr float kFt = 1.0f / 30.0f;
    constexpr float kDt = 1.0f / 170.0f;
    assert(ShouldInterpolateFrame(kDt, kFt));

    float rem = 0.0f;
    int swf_idx = 0;
    SfMatrix2F prev_m = MakeTranslatePx(key_tx[0], 0.0f);
    SfMatrix2F targ_m = prev_m;
    SfCxform prev_c = MakeAlpha(key_a[0]);
    SfCxform targ_c = prev_c;
    bool active_m = false;
    bool active_c = false;

    float last_fadein_tx = -1000.0f;
    float last_fadein_a = -1.0f;
    int fadein_frames = 0;
    int loop_static_frames = 0;

    for (int pc_frame = 0; pc_frame < 100 && swf_idx < 16; ++pc_frame) {
        rem += kDt;
        if (rem >= kFt) {
            rem -= kFt;
            const SfMatrix2F old_m = targ_m;
            const SfCxform old_c = targ_c;
            ++swf_idx;
            targ_m = MakeTranslatePx(key_tx[swf_idx], 0.0f);
            targ_c = MakeAlpha(key_a[swf_idx]);

            active_m = !Matrix2FEqual(old_m, targ_m) && IsSmoothMatrixStep(old_m, targ_m);
            active_c = !CxformEqual(old_c, targ_c) && IsSmoothCxformStep(old_c, targ_c);
            prev_m = old_m;
            prev_c = old_c;
        }

        const float alpha = ComputeSubframeAlpha(rem, kFt);
        const SfMatrix2F vis_m = active_m ? LerpMatrix2F(prev_m, targ_m, alpha) : targ_m;
        const SfCxform vis_c = active_c ? LerpCxform(prev_c, targ_c, alpha) : targ_c;

        if (swf_idx >= 1 && swf_idx <= 6) {
            // Strictly monotonic slide-in right and fade-in across ~34 frames @ 170 FPS.
            assert(vis_m.m[0][3] >= last_fadein_tx - 1e-3f);
            assert(vis_c.m[0][3] >= last_fadein_a - 1e-4f);
            last_fadein_tx = vis_m.m[0][3];
            last_fadein_a = vis_c.m[0][3];
            ++fadein_frames;
        } else if (swf_idx >= 7 && swf_idx <= 10) {
            // Loop hold: completely static, active flags dropped.
            assert(!active_m && !active_c);
            assert(std::fabs(vis_m.m[0][3] - 0.0f) < 1e-4f);
            assert(std::fabs(vis_c.m[0][3] - 1.0f) < 1e-4f);
            ++loop_static_frames;
        }
    }

    assert(fadein_frames >= 30);
    assert(loop_static_frames >= 18);
    assert(last_fadein_tx > -40.0f); // converged smoothly toward 0.00 twips
    assert(last_fadein_a > 0.90f);
}

// 2. Boss banner (fe.gfx NIGHTMARE SLAIN / PREY SLAUGHTERED) convergence, teleport guard, glow.
void TestBossBannerAndTeleportGuards() {
    // F1 -> F2 setup teleport: 490.10 -> 600.15 px = 110.05 px = 2201 twips (> 1600 twips cutoff).
    const SfMatrix2F f1 = MakeTranslatePx(490.10f, 199.95f);
    const SfMatrix2F f2 = MakeTranslatePx(600.15f, 199.95f);
    assert(!IsSmoothMatrixStep(f1, f2));

    // inventory.gfx sp#172 tab snap: 91.8 px = 1836 twips -> MUST be rejected.
    assert(!IsSmoothMatrixStep(MakeTranslatePx(0.0f, 0.0f), MakeTranslatePx(91.8f, 0.0f)));

    // F2 -> F3 genuine glide: 600.15 -> 596.20 px (-3.95 px = -79 twips) -> MUST pass.
    const SfMatrix2F f3 = MakeTranslatePx(596.20f, 199.95f);
    assert(IsSmoothMatrixStep(f2, f3));
    const SfMatrix2F mid = LerpMatrix2F(f2, f3, 0.5f);
    assert(std::fabs(mid.m[0][3] - 598.175f * 20.0f) < 1e-2f);

    // F30 glow flash: alpha 0.000 -> 0.301 -> MUST pass (<= 0.65).
    assert(IsSmoothCxformStep(MakeAlpha(0.000f), MakeAlpha(0.301f)));

    // Hard binary visibility cut via alpha 0.000 -> 1.000 -> MUST be rejected (> 0.65).
    assert(!IsSmoothCxformStep(MakeAlpha(0.000f), MakeAlpha(1.000f)));

    // NaN / Inf rejection.
    SfMatrix2F bad_m = f2;
    bad_m.m[0][3] = std::numeric_limits<float>::quiet_NaN();
    assert(!IsSmoothMatrixStep(f2, bad_m));

    // Mirror/reflection determinant sign flip rejection (sx: +1 -> -1).
    assert(!IsSmoothMatrixStep(MakeTranslatePx(0, 0, 1.0f, 1.0f),
                               MakeTranslatePx(0, 0, -1.0f, 1.0f)));
}

// 3. C++ ownership override check (0 ms cursor/input latency invariant).
void TestCppOwnershipYield() {
    const SfMatrix2F target = MakeTranslatePx(100.0f, 50.0f);
    const SfMatrix2F cpp_moved = MakeTranslatePx(100.0f, 82.0f);
    assert(Matrix2FEqual(target, target));
    assert(!Matrix2FEqual(target, cpp_moved));

    const SfCxform target_cx = MakeAlpha(0.5f);
    const SfCxform cpp_cx = MakeAlpha(1.0f);
    assert(CxformEqual(target_cx, target_cx));
    assert(!CxformEqual(target_cx, cpp_cx));
}

// 4. Low-FPS (<= ~35 FPS) bypass & invalid dt/frame_time guards.
void TestLowFpsAndBoundaryBypass() {
    constexpr float kFt30 = 1.0f / 30.0f;
    assert(!ShouldInterpolateFrame(1.0f / 30.0f, kFt30)); // 30 FPS -> bypass (0 ms lag)
    assert(!ShouldInterpolateFrame(1.0f / 34.0f, kFt30)); // 34 FPS -> bypass
    assert(!ShouldInterpolateFrame(0.0f, kFt30));         // dt == 0 flush -> bypass
    assert(!ShouldInterpolateFrame(-0.01f, kFt30));       // negative dt -> bypass
    assert(!ShouldInterpolateFrame(std::numeric_limits<float>::quiet_NaN(), kFt30));
    assert(!ShouldInterpolateFrame(1.0f / 170.0f, 0.0f)); // FrameTime == 0 -> bypass

    assert(ShouldInterpolateFrame(1.0f / 60.0f, kFt30));
    assert(ShouldInterpolateFrame(1.0f / 120.0f, kFt30));
    assert(ShouldInterpolateFrame(1.0f / 170.0f, kFt30));
    assert(ShouldInterpolateFrame(1.0f / 500.0f, kFt30));

    assert(ComputeSubframeAlpha(-0.1f, kFt30) == 0.0f);
    assert(ComputeSubframeAlpha(0.5f * kFt30, kFt30) > 0.499f &&
           ComputeSubframeAlpha(0.5f * kFt30, kFt30) < 0.501f);
    assert(ComputeSubframeAlpha(2.0f * kFt30, kFt30) == 1.0f);
}

// 5. Rotational polar/QR decomposition preserves unit determinant (zero shrinkage at 90 deg).
void TestRotationPolarInterpolation() {
    constexpr float kHalfPi = 1.5707963267948966f;
    const SfMatrix2F r0 = MakeRotate(0.0f, 10.0f, 20.0f, 1.0f);
    const SfMatrix2F r90 = MakeRotate(kHalfPi, 14.0f, 20.0f, 1.0f);

    const SfMatrix2F r45 = LerpMatrix2F(r0, r90, 0.5f);
    const float det = r45.m[0][0] * r45.m[1][1] - r45.m[0][1] * r45.m[1][0];
    // Pure linear lerp of 0->90 deg shrinks det to 0.5; polar lerp keeps det == 1.000!
    assert(std::fabs(det - 1.0f) < 1e-4f);
    assert(std::fabs(r45.m[0][0] - std::cos(kHalfPi * 0.5f)) < 1e-4f);
    assert(std::fabs(r45.m[1][0] - std::sin(kHalfPi * 0.5f)) < 1e-4f);
    assert(std::fabs(r45.m[0][3] - 12.0f * 20.0f) < 1e-2f);

    // Shortest-arc wrap across +-180 deg (+170 deg -> -170 deg goes through 180 deg, NOT 0 deg).
    constexpr float kDeg = 3.1415926535897932f / 180.0f;
    const SfMatrix2F a170 = MakeRotate(170.0f * kDeg);
    const SfMatrix2F am170 = MakeRotate(-170.0f * kDeg);
    const SfMatrix2F a180 = LerpMatrix2F(a170, am170, 0.5f);
    assert(a180.m[0][0] < -0.999f); // cos(180 deg) == -1
}

// 6. HUD HP/Stamina/Boss yellow damage-drain FPS-invariance (30 vs 60 vs 170 vs 240 FPS).
void TestHudGaugeFpsInvariance() {
    auto simulate_drain_time = [](int max_val, int start_val, int end_val, int fps) -> float {
        HudGaugeState st{};
        st.prev_input_val = start_val;
        st.anim_cur_val = start_val;
        st.yellow_val = start_val;
        st.hold_timer = 0.0f;
        st.prev_max_val = max_val;

        HudGaugeFracAccum frac{};
        HudGaugeInput in{};
        in.cur_val = end_val;
        in.rally_override = -1; // yellow damage-drain mode
        in.max_val = max_val;

        const float dt = 1.0f / static_cast<float>(fps);
        int prev_yel = start_val;
        for (int frame = 1; frame <= fps * 5; ++frame) {
            const auto res = StepHudGaugeFpsInvariant(st, frac, in, dt);
            assert(res.out_anim_val == end_val);
            assert(res.out_yellow_val <= prev_yel);
            assert(res.out_yellow_val >= end_val);
            prev_yel = res.out_yellow_val;
            if (res.out_yellow_val == end_val) {
                return static_cast<float>(frame) * dt;
            }
        }
        assert(false && "Gauge did not finish draining within 5 seconds");
        return -1.0f;
    };

    // Stamina bar (max = 120, spend 120 -> 60): 30 Hz step = 2/frame -> 1.00 s total!
    const float stam_30  = simulate_drain_time(120, 120, 60, 30);
    const float stam_60  = simulate_drain_time(120, 120, 60, 60);
    const float stam_170 = simulate_drain_time(120, 120, 60, 170);
    const float stam_240 = simulate_drain_time(120, 120, 60, 240);
    assert(std::fabs(stam_30 - 1.0f) < 0.04f);
    assert(std::fabs(stam_60 - stam_30) < 0.03f);
    assert(std::fabs(stam_170 - stam_30) < 0.03f);
    assert(std::fabs(stam_240 - stam_30) < 0.03f);

    // Player HP bar (max = 1100, drop 1100 -> 400): 30 Hz step = 24/frame -> ~0.97 s!
    const float hp_30  = simulate_drain_time(1100, 1100, 400, 30);
    const float hp_170 = simulate_drain_time(1100, 1100, 400, 170);
    const float hp_240 = simulate_drain_time(1100, 1100, 400, 240);
    assert(std::fabs(hp_170 - hp_30) < 0.04f);
    assert(std::fabs(hp_240 - hp_30) < 0.04f);

    // Boss HP bar (max = 4500, drop 4500 -> 3000): 30 Hz step = 100/frame -> 0.50 s!
    const float boss_30  = simulate_drain_time(4500, 4500, 3000, 30);
    const float boss_170 = simulate_drain_time(4500, 4500, 3000, 170);
    assert(std::fabs(boss_30 - 0.50f) < 0.04f);
    assert(std::fabs(boss_170 - boss_30) < 0.03f);

    // Orange Rally override (>= 0): exact passthrough, zero drain interference.
    {
        HudGaugeState st{400, 400, 500, 0.0f, 1000};
        HudGaugeFracAccum frac{};
        HudGaugeInput in{400, 650, 1000, 0, 0, 0, {}};
        const auto res = StepHudGaugeFpsInvariant(st, frac, in, 1.0f / 170.0f);
        assert(res.out_anim_val == 400);
        assert(res.out_yellow_val == 650);
        assert(st.yellow_val == 650);
    }

    // Hold timer (1.0 s pause) must delay drain equally at 30 FPS and 170 FPS.
    {
        HudGaugeState st{400, 400, 800, 1.0f, 1000};
        HudGaugeFracAccum frac{};
        HudGaugeInput in{400, -1, 1000, 0, 0, 0, {}};
        const float dt = 1.0f / 170.0f;
        for (int i = 0; i < 160; ++i) { // 0.941 s < 1.0 s -> MUST hold at 800
            const auto res = StepHudGaugeFpsInvariant(st, frac, in, dt);
            assert(res.out_yellow_val == 800);
        }
        // Advance past 1.0 s -> must start draining smoothly.
        for (int i = 0; i < 20; ++i) {
            StepHudGaugeFpsInvariant(st, frac, in, dt);
        }
        assert(st.yellow_val < 800 && st.yellow_val > 700);
    }
}

// 7. Concurrent thread-safety smoke test for OnMovieDestroyed & GetStats.
void TestConcurrentMovieMapSafety() {
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([t]() {
            for (int i = 0; i < 200; ++i) {
                void* fake_movie =
                    reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x100000 + t * 0x1000 + i * 8));
                BbUiInterp::OnMovieDestroyed(fake_movie);
                (void)BbUiInterp::GetStats();
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
}

} // namespace

int main() {
    TestIngameTopTrajectory170Fps();
    TestBossBannerAndTeleportGuards();
    TestCppOwnershipYield();
    TestLowFpsAndBoundaryBypass();
    TestRotationPolarInterpolation();
    TestHudGaugeFpsInvariance();
    TestConcurrentMovieMapSafety();
    std::printf("ui-interp-test: ALL 7 TEST SUITES PASSED\n");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_remo_seam.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>

namespace {

void TestBankIdClassification() {
    assert(BbRemoSeam::GParamBankId::IsCutsceneBank(221000040u)); // s21_00_0040 (Gehrman)
    assert(BbRemoSeam::GParamBankId::IsCutsceneBank(228000040u)); // s28_00_0040
    assert(BbRemoSeam::GParamBankId::IsCutsceneBank(200000000u));
    assert(BbRemoSeam::GParamBankId::IsCutsceneBank(299999999u));
    assert(!BbRemoSeam::GParamBankId::IsCutsceneBank(121000000u)); // m21_00_0000 (Hunter's Dream)
    assert(!BbRemoSeam::GParamBankId::IsCutsceneBank(135000000u)); // m35_00_0000 (Research Hall)
    assert(!BbRemoSeam::GParamBankId::IsCutsceneBank(0u));
    assert(!BbRemoSeam::GParamBankId::IsCutsceneBank(300000000u));
}

void TestEmptyBankBlendPolicy() {
    constexpr float kSceneBlend = BbRemoSeam::GParamBankId::kSceneSlotBlendSec; // 0.5f

    // Empty bank (first cutscene/map load or replay after unload) -> instant snap when enabled.
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(false, kSceneBlend, true) == 0.0f);
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(false, 0.0f, true) == 0.0f);

    // Opt-out (BB_GPARAM_EMPTY_SNAP=0) -> preserves original 0.5 s blend from defaults.
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(false, kSceneBlend, false) == kSceneBlend);

    // Already-active bank (map sub-zone override m35_00_0000 <-> m35_00_0100) -> always preserves blend.
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(true, kSceneBlend, true) == kSceneBlend);
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(true, kSceneBlend, false) == kSceneBlend);
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(true, 0.0f, true) == 0.0f);

    // Exact SceneGParamSlotCtrl (0x1d4fff0) cutscene loop: r15 = 0..4 all load the SAME fileKey.
    // Every single slot 0..4 MUST snap to 0.0f (regression test for slot 1..4 seeing slot 0!).
    constexpr std::uint64_t kCutsceneKey = 0x52100040ULL;
    constexpr std::uint64_t kMapBaseKey = 0x13500000ULL;
    constexpr std::uint64_t kMapSubZoneKey = 0x13500100ULL;
    BbRemoSeam::GParamSlotSummary slots[17]{};
    for (std::size_t r15 = 0; r15 < 5; ++r15) {
        const bool has_other =
            BbRemoSeam::HasOtherActiveOrBlendingSlot(slots, 17, kCutsceneKey);
        assert(!has_other);
        const float eff =
            BbRemoSeam::EffectiveEmptyBankBlendTime(has_other, kSceneBlend, true);
        assert(eff == 0.0f);
        slots[r15].target_file_key = kCutsceneKey;
        slots[r15].interpolating = (eff > 0.0f);
    }

    // Map bank: slot 0 base snaps; slot 1 different sub-zone MUST preserve 0.5 s blend!
    BbRemoSeam::GParamSlotSummary map_slots[17]{};
    assert(!BbRemoSeam::HasOtherActiveOrBlendingSlot(map_slots, 17, kMapBaseKey));
    map_slots[0].target_file_key = kMapBaseKey;
    map_slots[0].interpolating = false;
    assert(BbRemoSeam::HasOtherActiveOrBlendingSlot(map_slots, 17, kMapSubZoneKey));
    assert(BbRemoSeam::EffectiveEmptyBankBlendTime(
               BbRemoSeam::HasOtherActiveOrBlendingSlot(map_slots, 17, kMapSubZoneKey),
               kSceneBlend, true) == kSceneBlend);

    // If a same-key slot is mid-interpolation (returning from cleared sub-zone), preserve blend!
    map_slots[0].interpolating = true;
    assert(BbRemoSeam::HasOtherActiveOrBlendingSlot(map_slots, 17, kMapBaseKey));
}

void TestGehrmanCut0090ExposureAcrossFps() {
    // Reproduces the exact s21_00_0040 cut0090 timeline captured in logs/20261209_060508.log:
    //   - s21_00_0040.gparam.dcx finishes loading 72 ms before .remobnd.dcx (fast NVMe SSD)
    //   - ToneMap 309 is constructed with hardcoded default Exposure = 4.0f, target = 0.0f
    //   - cut0090 runs 10-frame pre-roll (10 / 30 = 0.3333 s), exiting at ~0.405 s < 0.500 s
    //   - Also verifies zero-preroll cutscenes (0.0 s pre-roll, 0.0 s I/O gap) at 30..240 Hz.
    constexpr float kDefaultExp = BbRemoSeam::GParamBankId::kDefaultToneMapExposure; // 4.0f
    constexpr float kTargetExp = 0.0f;
    constexpr float kReqBlend = BbRemoSeam::GParamBankId::kSceneSlotBlendSec; // 0.5f

    auto simulate_first_visible_exp = [](double io_gap_s, double preroll_s, double fps,
                                         bool snap_enabled) -> float {
        const float eff_blend =
            BbRemoSeam::EffectiveEmptyBankBlendTime(false, kReqBlend, snap_enabled);
        if (eff_blend <= 0.0f) {
            return kTargetExp;
        }
        const double elapsed_s = io_gap_s + preroll_s + (1.0 / fps);
        const float t = static_cast<float>(std::min(1.0, elapsed_s / double(eff_blend)));
        return kDefaultExp * (1.0f - t) + kTargetExp * t;
    };

    // Unfixed (BB_GPARAM_EMPTY_SNAP=0) reproduces the exact ~0.666 exposure leak at 170 Hz.
    const float leaked_170 = simulate_first_visible_exp(0.072, 10.0 / 30.0, 170.0, false);
    assert(leaked_170 > 0.55f && leaked_170 < 0.80f);

    // Fixed (BB_GPARAM_EMPTY_SNAP=1) yields exact 0.0f at every FPS, with or without pre-roll.
    for (double fps : {30.0, 60.0, 90.0, 120.0, 144.0, 170.0, 240.0, 500.0}) {
        assert(simulate_first_visible_exp(0.072, 10.0 / 30.0, fps, true) == 0.0f);
        assert(simulate_first_visible_exp(0.0, 0.0, fps, true) == 0.0f);
    }
}

void TestPreRollCapDtStabilizerGuard() {
    // At 60/90/120/144/170/240 Hz, unlocked cutscene pre-roll (SprjFlipper+0x273 != 0) can run
    // at 2..6 ms/tick, which falls inside [0.35*target, 1.85*target] for 60..170 Hz caps.
    // ShouldStabilizeCapDt MUST reject every pre-roll frame regardless of FPS cap.
    for (double fps : {30.0, 60.0, 90.0, 120.0, 144.0, 170.0, 240.0}) {
        const double target_d = 1.0 / fps;
        const float dt_mid = static_cast<float>(target_d * 0.50);
        const float dt_exact = static_cast<float>(target_d);

        // Pre-roll active (r273 = 1) -> never stabilize.
        assert(!BbRemoSeam::ShouldStabilizeCapDt(1u, true, true, 0u, dt_mid, dt_mid, target_d));
        assert(!BbRemoSeam::ShouldStabilizeCapDt(1u, true, true, 0u, dt_exact, dt_exact, target_d));

        // Normal frame (r273 = 0) within band -> stabilize.
        assert(BbRemoSeam::ShouldStabilizeCapDt(0u, true, true, 0u, dt_exact, dt_exact, target_d));
        assert(BbRemoSeam::ShouldStabilizeCapDt(0u, true, true, 1u, dt_mid, dt_mid, target_d));

        // Invalid states -> never stabilize.
        assert(!BbRemoSeam::ShouldStabilizeCapDt(0u, false, true, 0u, dt_exact, dt_exact, target_d));
        assert(!BbRemoSeam::ShouldStabilizeCapDt(0u, true, false, 0u, dt_exact, dt_exact, target_d));
        assert(!BbRemoSeam::ShouldStabilizeCapDt(0u, true, true, 2u, dt_exact, dt_exact, target_d));
        assert(!BbRemoSeam::ShouldStabilizeCapDt(
            0u, true, true, 0u, std::numeric_limits<float>::quiet_NaN(), dt_exact, target_d));
        assert(!BbRemoSeam::ShouldStabilizeCapDt(0u, true, true, 0u, 0.0f, dt_exact, target_d));
        const float dt_too_fast = static_cast<float>(target_d * 0.30);
        const float dt_too_slow = static_cast<float>(target_d * 2.00);
        assert(!BbRemoSeam::ShouldStabilizeCapDt(0u, true, true, 0u, dt_too_fast, dt_too_fast, target_d));
        assert(!BbRemoSeam::ShouldStabilizeCapDt(0u, true, true, 0u, dt_too_slow, dt_too_slow, target_d));
    }
}

void TestCutscenePreRollFastStep() {
    constexpr float kMinDt = 1.0f / 480.0f;
    constexpr float kFrame30 = BbRemoSeam::PreRoll::kPs4StepSec; // 1/30 s

    // Signal selection: pacer_wait_hooked uses prev_reset_273; fallback uses skip_270.
    assert(BbRemoSeam::IsCutscenePreRollTick(true, 1u, 0u));
    assert(BbRemoSeam::IsCutscenePreRollTick(true, 1u, 1u));
    assert(!BbRemoSeam::IsCutscenePreRollTick(true, 0u, 1u));
    assert(!BbRemoSeam::IsCutscenePreRollTick(true, 0u, 0u));
    assert(BbRemoSeam::IsCutscenePreRollTick(false, 0u, 1u));
    assert(!BbRemoSeam::IsCutscenePreRollTick(false, 1u, 0u));

    // Normal rendered frame: clamps measured dt to [min_dt, 1/30].
    const float dt_170 = 1.0f / 170.0f;
    assert(std::fabs(BbRemoSeam::EffectiveFrameDt(dt_170, kMinDt, kFrame30, false, true) - dt_170) < 1e-6f);
    assert(BbRemoSeam::EffectiveFrameDt(0.0005f, kMinDt, kFrame30, false, true) == kMinDt);
    assert(BbRemoSeam::EffectiveFrameDt(0.100f, kMinDt, kFrame30, false, true) == kFrame30);
    assert(BbRemoSeam::EffectiveFrameDt(std::numeric_limits<float>::quiet_NaN(), kMinDt, kFrame30, false, true) == kFrame30);

    // Pre-roll tick: PS4-parity 1/30 s when enabled; real-time measured clamp when opted out.
    assert(BbRemoSeam::EffectiveFrameDt(0.0008f, kMinDt, kFrame30, true, true) == kFrame30);
    assert(BbRemoSeam::EffectiveFrameDt(0.0008f, kMinDt, kFrame30, true, false) == kMinDt);

    // Exact MQB CutStart/MoviePlayerUpdate pre-roll tick count simulation:
    //   - s21_00_0040 cut0010 (preRoll_44 = 0 -> default 10.0f frames, remainder = 0.076f)
    //   - s21_00_0040 cut0040 (preRoll_44 = 29 -> 29.0f frames, remainder = 0.0f)
    auto sim_preroll = [&](float start_frame, float target_frame, bool fast_on) {
        float cur = start_frame;
        int ticks = 0;
        while (cur < target_frame && ticks < 10000) {
            const float step_dt =
                BbRemoSeam::EffectiveFrameDt(0.001f, kMinDt, kFrame30, true, fast_on);
            cur += 30.0f * step_dt;
            ++ticks;
        }
        return std::pair<int, float>{ticks, cur};
    };

    // Unfixed: cut0010 takes 159 ticks (~333 ms freeze), cut0040 takes 464 ticks (~967 ms freeze).
    const auto [slow10_ticks, slow10_end] = sim_preroll(-10.0f + 0.076f, 0.0f, false);
    const auto [slow29_ticks, slow29_end] = sim_preroll(0.0f, 29.0f, false);
    assert(slow10_ticks == 159 && slow10_end >= 0.0f);
    assert(slow29_ticks == 464 && slow29_end >= 29.0f);

    // Fixed: exact PS4 tick counts (10 and 29 ticks -> ~10-30 ms wall time) with exact phase!
    const auto [fast10_ticks, fast10_end] = sim_preroll(-10.0f + 0.076f, 0.0f, true);
    const auto [fast29_ticks, fast29_end] = sim_preroll(0.0f, 29.0f, true);
    assert(fast10_ticks == 10 && std::fabs(fast10_end - 0.076f) < 1e-4f);
    assert(fast29_ticks == 29 && std::fabs(fast29_end - 29.0f) < 1e-4f);
}

void TestLowFpsSimSplit() {
    constexpr std::uint64_t kFrame30Ns = 33'333'334ull;
    // 30+ FPS, uncapped, disabled, or loading burst: untouched (subticks = 1).
    for (std::uint64_t ns : {0ull, 5'882'353ull, 16'666'667ull, 33'333'333ull}) {
        const auto s = BbRemoSeam::ComputeLowFpsSimSplit(ns, true, false);
        assert(s.subticks_per_render == 1u && s.sim_period_ns == ns);
    }
    assert(BbRemoSeam::ComputeLowFpsSimSplit(66'666'667ull, false, false).subticks_per_render == 1u);
    assert(BbRemoSeam::ComputeLowFpsSimSplit(66'666'667ull, true, true).subticks_per_render == 1u);

    // Sub-30 FPS caps using real IEEE-754 float(1.0f / fps) conversion (catches +3.5 ns rounding
    // where 1.0f/15.0f = 66,666,670 ns > 2 * 33,333,334 ns): exact 100% real-time simulation.
    struct Case {
        int fps;
        std::uint32_t want_n;
    };
    for (const auto& tc : {Case{30, 1u}, Case{24, 2u}, Case{20, 2u}, Case{15, 2u}, Case{10, 3u}, Case{5, 6u}}) {
        const float target_s = 1.0f / static_cast<float>(tc.fps);
        const std::uint64_t render_ns =
            static_cast<std::uint64_t>(std::llround(double(target_s) * 1'000'000'000.0));
        const auto s = BbRemoSeam::ComputeLowFpsSimSplit(render_ns, true, false);
        assert(s.subticks_per_render == tc.want_n);
        assert(s.sim_period_ns <= kFrame30Ns + 100'000ull);
        const std::uint64_t total_sim_ns = s.sim_period_ns * s.subticks_per_render;
        assert(render_ns - total_sim_ns < tc.want_n); // Sub-nanosecond real-time conservation
    }

    // Spiral-of-death guard: skip intermediate sub-ticks only when CPU work <= 25 ms.
    assert(!BbRemoSeam::ShouldSkipRenderSubtick(0u, 2u, 3'000'000ull));
    assert(BbRemoSeam::ShouldSkipRenderSubtick(1u, 2u, 3'000'000ull));
    assert(!BbRemoSeam::ShouldSkipRenderSubtick(1u, 2u, 26'000'000ull));
    assert(!BbRemoSeam::ShouldSkipRenderSubtick(1u, 1u, 3'000'000ull));
}

void TestCutsceneAndMoviePointerSuppression() {
    // SprjRemoMan::StepUpdate (+0x168): active iff ins_count > 0 and playing|visible|preroll set.
    assert(!BbRemoSeam::IsRemoCutscenePlaying(0u, 0x07u));
    assert(!BbRemoSeam::IsRemoCutscenePlaying(1u, 0x00u));
    assert(!BbRemoSeam::IsRemoCutscenePlaying(1u, 0x20u)); // fade layer 3 blackout bit alone
    assert(BbRemoSeam::IsRemoCutscenePlaying(1u, 0x01u));  // playing
    assert(BbRemoSeam::IsRemoCutscenePlaying(1u, 0x02u));  // visible
    assert(BbRemoSeam::IsRemoCutscenePlaying(1u, 0x04u));  // preroll

    // Title screen (no movie, no cutscene): pointer shown.
    assert(BbRemoSeam::ShouldWantMenuPointer(true, false, false, false, false));
    // Pre-rendered AvPlayer movie (sprj_opening.mp4 / advertise / credits): pointer always hidden.
    assert(!BbRemoSeam::ShouldWantMenuPointer(true, false, true, true, false));
    assert(!BbRemoSeam::ShouldWantMenuPointer(true, true, true, true, false));
    // Intro Remo cutscene ("Oh, yes... Paleblood" / wolf) while MenuFlow+0xb11 == 0 and no dialog:
    // pointer hidden, stale list-focus tail also suppressed.
    assert(!BbRemoSeam::ShouldWantMenuPointer(true, false, false, false, true));
    assert(!BbRemoSeam::ShouldWantMenuPointer(true, false, true, false, true));
    // Character Creation / contract signing opened mid-intro (menu_open == true): pointer shown!
    assert(BbRemoSeam::ShouldWantMenuPointer(true, true, false, false, true));
    // Regular gameplay (no title, no menu): pointer hidden; popup list focus shows it.
    assert(!BbRemoSeam::ShouldWantMenuPointer(false, false, false, false, false));
    assert(BbRemoSeam::ShouldWantMenuPointer(false, false, true, false, false));

    // Lock-free atomic Remo active bridge roundtrip.
    assert(!BbRemoSeam::IsRemoCutsceneActive());
    BbRemoSeam::SetRemoCutsceneActive(true);
    assert(BbRemoSeam::IsRemoCutsceneActive());
    BbRemoSeam::SetRemoCutsceneActive(false);
    assert(!BbRemoSeam::IsRemoCutsceneActive());
}

} // namespace

int main() {
    TestBankIdClassification();
    TestEmptyBankBlendPolicy();
    TestGehrmanCut0090ExposureAcrossFps();
    TestPreRollCapDtStabilizerGuard();
    TestCutscenePreRollFastStep();
    TestLowFpsSimSplit();
    TestCutsceneAndMoviePointerSuppression();
    std::printf("test_remo_seam: ALL PASSED\n");
    return 0;
}

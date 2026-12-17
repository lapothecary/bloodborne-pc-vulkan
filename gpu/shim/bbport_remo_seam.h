// SPDX-FileCopyrightText: Copyright 2026 bloodborne-pc-vulkan
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace BbRemoSeam {

/// Exact Bloodborne CUSA03173 eboot.bin VMAs and struct offsets for the cutscene playback
/// (SprjRemo / SprjRemoMan / SprjRemoIns / MQB MoviePlayer / Cut), screen fade (SprjFade),
/// frame pacer (SprjFlipper), graphics render-skip (SprjGraphics), and Yebis2 global post config.
namespace Vma {
inline constexpr std::uint64_t kSprjRemoSingleton      = 0x5540058ULL; // SprjRemo**
inline constexpr std::uint64_t kSprjFadeSingleton      = 0x5540068ULL; // SprjFade**
inline constexpr std::uint64_t kSprjGraphicsSingleton  = 0x5540190ULL; // SprjGraphics**
inline constexpr std::uint64_t kSprjFlipperSingleton   = 0x55404f8ULL; // SprjFlipper**
inline constexpr std::uint64_t kYebisGlobalPostCfg     = 0x55406e0ULL; // static YebisPostCfg struct
inline constexpr std::uint64_t kSprjRemoInsPlayWait    = 0x1cf4c70ULL;
inline constexpr std::uint64_t kSprjRemoManStepUpdate  = 0x1cfa670ULL;
inline constexpr std::uint64_t kRemoFadeTaskUpdate     = 0x1ce7770ULL;
inline constexpr std::uint64_t kRemoGParamToneMapUpd   = 0x1cea5a0ULL;
inline constexpr std::uint64_t kFadeLayerUpdate        = 0x1d27ff0ULL;
inline constexpr std::uint64_t kSprjFadeUpdate         = 0x1d28990ULL;
inline constexpr std::uint64_t kSprjGraphicsBeginFrame = 0x1d971e0ULL;
inline constexpr std::uint64_t kGameSceneDraw          = 0x1d92030ULL;
inline constexpr std::uint64_t kSprjFlipperStep        = 0x2034770ULL;
inline constexpr std::uint64_t kSprjFlipperSkipSleep   = 0x2034a56ULL; // or dl, [r12+0x273]; jne 0x2034c65
inline constexpr std::uint64_t kSprjFlipperClearPreRoll= 0x2034f4cULL; // mov byte [r12+0x273], 0
inline constexpr std::uint64_t kFD4RemoManagerSingleton= 0x54b22c0ULL; // +0x98 = DefaultPreRoll (10.0f)
inline constexpr std::uint64_t kFD4RemoManagerPreRoll  = 0x1026bd0ULL; // returns [FD4RemoManager+0x98]
inline constexpr std::uint64_t kSprjRemoInitDefaultPre = 0x1cf9348ULL; // mov dword [rbp-0x8c], 0x41200000 (10.0f)
inline constexpr std::uint64_t kSprjRemoSetPreRollSkip = 0x1cf4f85ULL; // SOLE writer of [SprjFlipper+0x273] = 1
inline constexpr std::uint64_t kMoviePlayerUpdate      = 0x1020fd0ULL;
inline constexpr std::uint64_t kMoviePlayerIsPreRolling= 0x1022380ULL; // curFrame (+0x78) < CutGetPreRoll (0x1065a70)
inline constexpr std::uint64_t kCutGetPreRoll          = 0x1065a70ULL; // returns (float)cut->hdr->+0x44
inline constexpr std::uint64_t kCutStart               = 0x1065ad0ULL; // curFrame = (preRoll>0) ? 0.0f : -DefaultPreRoll
inline constexpr std::uint64_t kCutUpdate              = 0x1065c50ULL;
inline constexpr std::uint64_t kCutCameraCurveEval     = 0x1030650ULL; // cubic Hermite spline on float curFrame
// Scene GParam bank loading & interpolation (0x1d4fff0 -> 0x221bb70 -> 0x2203920 -> 0x2184ff0)
inline constexpr std::uint64_t kSceneGParamSlotUpdate  = 0x1d4fff0ULL; // loads map/remo gparam with 0.5f at 0x1d50583
inline constexpr std::uint64_t kSceneGParamSlotUnload  = 0x1d4f620ULL; // clears slots 0..4 with 0.5f via 0x221be00
inline constexpr std::uint64_t kLoadAllGParamBanks     = 0x221bb70ULL;
inline constexpr std::uint64_t kUnloadAllGParamBanks   = 0x221be00ULL;
inline constexpr std::uint64_t kToneMapBankLoadStream  = 0x2203920ULL;
inline constexpr std::uint64_t kGParamSetOverrideSlot  = 0x2184ff0ULL;
inline constexpr std::uint64_t kGParamClearOverride    = 0x2185b50ULL;
inline constexpr std::uint64_t kGParamUpdateAndStep    = 0x21842b0ULL;
inline constexpr std::uint64_t kGParamWorkerExecute    = 0x21880a0ULL;
inline constexpr std::uint64_t kToneMapParamEval       = 0xe8a710ULL;
inline constexpr std::uint64_t kToneMapEntryConstruct  = 0xe8ad90ULL; // defaults Exposure = 4.0f (0x40800000) at +0x08
} // namespace Vma

namespace GParamBankId {
// Exact bank ID ranges decoded in SceneGParamSlotCtrl (0x1d501e2..0x1d50361):
inline constexpr std::uint32_t kMapMin     = 100'000'000u; // 0x05f5e100: mAA_BB_CCCC
inline constexpr std::uint32_t kMapMax     = 199'999'999u; // 0x0bebc1ff
inline constexpr std::uint32_t kCutsceneMin = 200'000'000u; // 0x0bebc200: sAA_BB_CCCC (e.g. s21_00_0040 = 221000040)
inline constexpr std::uint32_t kCutsceneMax = 299'999'999u; // 0x11e1a2ff
inline constexpr float kDefaultToneMapExposure = 4.0f;      // 0xe8adf9: hardcoded constructor default
inline constexpr float kSceneSlotBlendSec      = 0.5f;      // 0x1d50583 (@0x4928d00)

[[nodiscard]] constexpr bool IsCutsceneBank(std::uint32_t bank_id) noexcept {
    return bank_id >= kCutsceneMin && bank_id <= kCutsceneMax;
}
} // namespace GParamBankId

struct GParamSlotSummary {
    std::uint64_t target_file_key = 0xFFFFFFFFFFFFFFFFULL;
    bool interpolating = false;
};

/// Returns true iff any slot in `slots[0..16]` holds a DIFFERENT file key than `new_file_key`
/// or is currently mid-interpolation. SceneGParamSlotCtrl (0x1d4fff0) loads all 5 slots r15=0..4
/// with the exact same cutscene fileKey in one loop; slots 1..4 must also snap rather than
/// blending from uninitialized defaults because slot 0 already received the same fileKey.
[[nodiscard]] constexpr bool HasOtherActiveOrBlendingSlot(const GParamSlotSummary* slots,
                                                          std::size_t count,
                                                          std::uint64_t new_file_key) noexcept {
    if (!slots) return false;
    for (std::size_t s = 0; s < count; ++s) {
        if (slots[s].target_file_key != 0xFFFFFFFFFFFFFFFFULL &&
            (slots[s].target_file_key != new_file_key || slots[s].interpolating)) {
            return true;
        }
    }
    return false;
}

/// Returns the effective blend duration for GParamManager::SetOverrideSlotTargetWithBlendTime.
/// When a subGroupId has no other active/blending file key (initial map/cutscene bank load,
/// 5-slot duplicate cutscene loop r15=0..4, or replay after unload), blending from hardcoded
/// constructor defaults (e.g. ToneMapExposure = 4.0f -> 0.0f over 0.5 s) flashes cutscenes.
[[nodiscard]] constexpr float EffectiveEmptyBankBlendTime(bool has_other_active_or_blending_slot,
                                                          float requested_blend_time,
                                                          bool snap_enabled) noexcept {
    if (snap_enabled && !has_other_active_or_blending_slot && requested_blend_time > 0.0f) {
        return 0.0f;
    }
    return requested_blend_time;
}

/// Returns true when BB_CAP_DT_STABILIZE is allowed to smooth this frame's dt toward target_d.
/// Cutscene pre-roll ticks (SprjFlipper+0x273 != 0) intentionally bypass PacerWait sleep and run
/// unlocked; stabilizing them would stretch pre-roll dt and inject negative debt into cut 0.
[[nodiscard]] inline bool ShouldStabilizeCapDt(std::uint8_t prev_reset_273, bool epoch_match,
                                               bool target_match, std::uint32_t miss_streak,
                                               float measured_s, float dt_s,
                                               double target_d) noexcept {
    return prev_reset_273 == 0u && epoch_match && target_match && miss_streak < 2u &&
           std::isfinite(measured_s) && measured_s > 0.0f && target_d > 0.0 &&
           double(dt_s) >= target_d * 0.35 && double(dt_s) <= target_d * 1.85;
}

/// Exact MQB cutscene pre-roll constants from eboot.bin (0x1cf9348 / 0x1065ad0 / 0x1022380).
namespace PreRoll {
inline constexpr float kDefaultFrames30 = 10.0f;         // 0x1cf9348: 0x41200000 (10.0f)
inline constexpr float kPs4StepSec      = 1.0f / 30.0f;  // 0x20348b3: 0x3d088889 (SprjFlipper+0x18)
} // namespace PreRoll

/// Opt-out env guard for PS4-parity 1/30 s stepping on unrendered cutscene pre-roll ticks
/// (default enabled; set BB_REMO_PREROLL_FAST=0 to restore real-time unrendered pre-roll).
[[nodiscard]] inline bool FastPreRollEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_REMO_PREROLL_FAST");
        return !env || !*env || !(env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

/// Identifies an unrendered cutscene pre-roll tick. SprjRemoInsPlayWait (0x1cf4f85) is the sole
/// writer of SprjFlipper+0x273 across eboot.bin; when PacerWait is hooked, prev_reset_273 captures
/// that exact flag before 0x2034f4c clears it. When PacerWait is not hooked, SprjFlipper+0x270
/// (SkipRender270, set by 0x2034c69/0x2034d8e) is the surviving render-skip signal.
[[nodiscard]] constexpr bool IsCutscenePreRollTick(bool pacer_wait_hooked,
                                                   std::uint8_t prev_reset_273,
                                                   std::uint8_t skip_270) noexcept {
    return pacer_wait_hooked ? (prev_reset_273 != 0u) : (skip_270 != 0u);
}

/// Computes the simulation step dt for FrameStep (0x2018e36).
/// On original PS4 (30 FPS), SprjFlipper+0x273 skips pacer sleep and rendering (SkipRender270=1)
/// while keeping simulation dt at 1/30 s so a 10-frame cut pre-roll finishes in 10 fast CPU ticks
/// (~10-15 ms, invisible) and a 29-frame pre-roll (e.g. s21_00_0040 cut0040) finishes in ~30 ms.
/// Feeding measured ~1-2 ms wall time into unrendered pre-roll ticks stretched 10-frame pre-rolls
/// to ~160-340 ticks (~342 ms frozen screen at EVERY camera cut) and 29-frame pre-rolls to ~1000 ms.
[[nodiscard]] inline float EffectiveFrameDt(float measured_s, float min_dt_s, float frame30_s,
                                            bool is_preroll_tick,
                                            bool fast_preroll_enabled) noexcept {
    if (fast_preroll_enabled && is_preroll_tick) {
        return frame30_s;
    }
    return std::clamp(std::isfinite(measured_s) ? measured_s : frame30_s, min_dt_s, frame30_s);
}

struct LowFpsSimSplit {
    std::uint32_t subticks_per_render = 1u; ///< 1 for >= 30 FPS / uncapped; 2..6 for 5..29 FPS cap
    std::uint64_t sim_period_ns = 0ull;     ///< render_period_ns / subticks_per_render (<= 1/30 s)
};

/// Decouples simulation cadence from sub-30 FPS display caps using Bloodborne's native
/// SprjFlipper+0x270 -> SprjGraphics+0xB2 SkipRender gate so gameplay/menus stay 100% real-time.
[[nodiscard]] constexpr LowFpsSimSplit ComputeLowFpsSimSplit(std::uint64_t render_period_ns,
                                                             bool enabled,
                                                             bool loading_burst) noexcept {
    constexpr std::uint64_t kFrame30Ns = 33'333'334ull;
    constexpr std::uint64_t kRoundTolNs = 100'000ull; // Absorbs float(1.0f / 15.0f) +3.5 ns rounding
    constexpr std::uint32_t kMaxSubticks = 6u;        // Down to 5 FPS at full 30 Hz simulation
    if (!enabled || loading_burst || render_period_ns <= kFrame30Ns + kRoundTolNs) {
        return {1u, render_period_ns};
    }
    const std::uint64_t adj_ns = render_period_ns - kRoundTolNs;
    const std::uint64_t raw_n = (adj_ns + kFrame30Ns - 1ull) / kFrame30Ns;
    const std::uint32_t n =
        raw_n > kMaxSubticks ? kMaxSubticks
                             : (raw_n < 2ull ? 2u : static_cast<std::uint32_t>(raw_n));
    return {n, render_period_ns / n};
}

/// Spiral-of-death guard: only skip rendering on intermediate sub-ticks when active simulation CPU
/// work is fast enough (< 25 ms) to sustain >= 30 Hz simulation.
[[nodiscard]] constexpr bool ShouldSkipRenderSubtick(std::uint32_t subtick_idx,
                                                     std::uint32_t subticks_per_render,
                                                     std::uint64_t prev_active_work_ns) noexcept {
    constexpr std::uint64_t kMaxSimWorkNs = 25'000'000ull;
    return subticks_per_render > 1u && subtick_idx != 0u && prev_active_work_ns <= kMaxSimWorkNs;
}

/// Returns true when SprjRemoMan has at least one active, visible, or pre-rolling Remo cutscene
/// instance (`ins_count > 0` and `(remo_flags & 0x07) != 0`, matching `SprjRemoMan::StepUpdate`
/// at `eboot.bin 0x1cfa670`).
[[nodiscard]] constexpr bool IsRemoCutscenePlaying(std::uint64_t ins_count,
                                                   std::uint8_t remo_flags) noexcept {
    return ins_count > 0u && (remo_flags & 0x07u) != 0u;
}

/// Pure menu-pointer decision helper suppressing the OS cursor during pre-rendered AvPlayer
/// movies (`sprj_opening.mp4`, `sprj_advertise.mp4`, `sprj_staffroll*.mp4`) and real-time
/// `SprjRemo` cutscenes:
/// - While an AvPlayer movie is active (`video_active`), no Scaleform menu is interactive over it.
/// - While a real-time `Remo` cutscene is active (`remo_playing`), suppress title-state
///   (`MenuFlow+0xb11 == 0`) and stale list-focus tails, while still allowing an active Scaleform
///   menu/dialog (`menu_open`, e.g. Character Creation / blood contract mid-intro) to show the
///   mouse pointer normally.
[[nodiscard]] constexpr bool ShouldWantMenuPointer(bool title_state, bool menu_open,
                                                   bool list_focus_recent, bool video_active,
                                                   bool remo_playing) noexcept {
    if (video_active) {
        return false;
    }
    if (menu_open) {
        return true;
    }
    if (remo_playing) {
        return false;
    }
    return title_state || list_focus_recent;
}

inline std::atomic<bool>& ActiveRemoCutsceneFlag() noexcept {
    static std::atomic<bool> flag{false};
    return flag;
}

inline void SetRemoCutsceneActive(bool active) noexcept {
    ActiveRemoCutsceneFlag().store(active, std::memory_order_relaxed);
}

[[nodiscard]] inline bool IsRemoCutsceneActive() noexcept {
    return ActiveRemoCutsceneFlag().load(std::memory_order_relaxed);
}

namespace Off {
// SprjRemo
inline constexpr std::size_t kSprjRemo_ManPtr           = 0x008; // SprjRemoMan*

// SprjRemoMan
inline constexpr std::size_t kRemoMan_InsListHead       = 0x0d0; // DLList sentinel node*
inline constexpr std::size_t kRemoMan_InsCount          = 0x0d8; // uint64_t
inline constexpr std::size_t kRemoMan_Flags             = 0x168; // bit0=playing, bit1=visible, bit2=preroll
inline constexpr std::size_t kRemoMan_GparamOverride    = 0x170; // &remoData->+0x560

// SprjRemoIns
inline constexpr std::size_t kRemoIns_DataPtr           = 0x0d0; // RemoData*
inline constexpr std::size_t kRemoIns_PlayerWrapPtr     = 0x0e0; // MoviePlayerWrap*
inline constexpr std::size_t kRemoIns_Flags             = 0x13c; // bit0=active, bit1=visible, bit2=preroll

// MoviePlayerWrap / MoviePlayer / Cut
inline constexpr std::size_t kPlayerWrap_PlayerPtr      = 0x008; // MoviePlayer*
inline constexpr std::size_t kMoviePlayer_CutsArray     = 0x278; // Cut**
inline constexpr std::size_t kMoviePlayer_CutCount      = 0x298; // int32_t
inline constexpr std::size_t kMoviePlayer_CutIdx        = 0x29c; // int32_t
inline constexpr std::size_t kCut_CurFrame              = 0x078; // float
inline constexpr std::size_t kCut_PrevFrame             = 0x07c; // float

// RemoGparamOverride (&remoData->+0x560; ToneMap slot is +0x50..+0x64 in 0x1d8f8a8)
inline constexpr std::size_t kRemoGparam_ToneMapDstBank = 0x050; // int32_t
inline constexpr std::size_t kRemoGparam_ToneMapDstId   = 0x054; // int32_t

// SprjFade / FadeLayer (7 layers: 0..6; Layer 3 = SprjRemoMan blackout, Layer 4 = MQB RemoFadeTask)
inline constexpr std::size_t kSprjFade_Layer0           = 0x010; // FadeLayer*[7]
inline constexpr std::size_t kFadeLayer_CurA            = 0x018; // float
inline constexpr std::size_t kFadeLayer_DstA            = 0x028; // float
inline constexpr std::size_t kFadeLayer_RemSec          = 0x038; // float

// SprjFlipper
inline constexpr std::size_t kFlipper_MeasuredSec       = 0x264; // float
inline constexpr std::size_t kFlipper_SkipRender270     = 0x270; // uint8_t
inline constexpr std::size_t kFlipper_Reset271          = 0x271; // uint8_t
inline constexpr std::size_t kFlipper_PreRollSkip273    = 0x273; // uint8_t
inline constexpr std::size_t kFlipper_ClothSettle274    = 0x274; // uint8_t

// SprjGraphics
inline constexpr std::size_t kGraphics_SkipDrawB2       = 0x0b2; // uint8_t

// YebisGlobalPostCfg (0x55406e0)
inline constexpr std::size_t kYebisCfg_AutoExp          = 0x050; // uint32_t
inline constexpr std::size_t kYebisCfg_Exposure         = 0x098; // float
} // namespace Off

struct RemoFrameSnapshot {
    std::uint8_t remo_flags = 0;
    std::uint8_t gfx_skip_b2 = 0;
    std::int32_t cut_idx = -1;
    std::int32_t cut_count = 0;
    float cur_frame = 0.0f;
    float prev_frame = 0.0f;
    std::int32_t tonemap_id = -1;
    std::uint32_t yebis_auto_exp = 0;
    float yebis_exposure = -1.0f;
    float fade3_cur = 0.0f;
    float fade3_dst = 0.0f;
    float fade3_rem = 0.0f;
    float fade4_cur = 0.0f;
    float fade4_dst = 0.0f;
    float fade4_rem = 0.0f;
    int max_other_layer = -1;
    float max_other_alpha = 0.0f;
};

[[nodiscard]] inline bool TraceEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_REMO_TRACE");
        return env && *env && !(env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

[[nodiscard]] inline RemoFrameSnapshot SnapshotState(std::uint64_t image_base) noexcept {
    RemoFrameSnapshot s{};
    if (image_base == 0) return s;

    const auto read_ptr = [](std::uint64_t addr) noexcept -> const std::uint8_t* {
        if (addr < 0x10000ULL) return nullptr;
        return *reinterpret_cast<const std::uint8_t* const*>(addr);
    };

    if (const auto* gfx = read_ptr(image_base + Vma::kSprjGraphicsSingleton)) {
        s.gfx_skip_b2 = gfx[Off::kGraphics_SkipDrawB2];
    }

    const auto* yebis = reinterpret_cast<const std::uint8_t*>(image_base + Vma::kYebisGlobalPostCfg);
    s.yebis_auto_exp = *reinterpret_cast<const std::uint32_t*>(yebis + Off::kYebisCfg_AutoExp);
    s.yebis_exposure = *reinterpret_cast<const float*>(yebis + Off::kYebisCfg_Exposure);

    if (const auto* fade = read_ptr(image_base + Vma::kSprjFadeSingleton)) {
        for (int i = 0; i < 7; ++i) {
            const auto* layer = *reinterpret_cast<const std::uint8_t* const*>(
                fade + Off::kSprjFade_Layer0 + static_cast<std::size_t>(i) * 8u);
            if (!layer) continue;
            const float ca = *reinterpret_cast<const float*>(layer + Off::kFadeLayer_CurA);
            const float da = *reinterpret_cast<const float*>(layer + Off::kFadeLayer_DstA);
            const float rs = *reinterpret_cast<const float*>(layer + Off::kFadeLayer_RemSec);
            if (i == 3) {
                s.fade3_cur = ca;
                s.fade3_dst = da;
                s.fade3_rem = rs;
            } else if (i == 4) {
                s.fade4_cur = ca;
                s.fade4_dst = da;
                s.fade4_rem = rs;
            } else if (ca > s.max_other_alpha) {
                s.max_other_alpha = ca;
                s.max_other_layer = i;
            }
        }
    }

    if (const auto* remo = read_ptr(image_base + Vma::kSprjRemoSingleton)) {
        const auto* man = *reinterpret_cast<const std::uint8_t* const*>(remo + Off::kSprjRemo_ManPtr);
        if (man) {
            s.remo_flags = man[Off::kRemoMan_Flags];
            if (const auto* gp = *reinterpret_cast<const std::uint8_t* const*>(
                    man + Off::kRemoMan_GparamOverride)) {
                s.tonemap_id = *reinterpret_cast<const std::int32_t*>(gp + Off::kRemoGparam_ToneMapDstId);
            }
            const auto ins_cnt = *reinterpret_cast<const std::uint64_t*>(man + Off::kRemoMan_InsCount);
            if (ins_cnt > 0u) {
                const auto* head = *reinterpret_cast<const std::uint8_t* const*>(
                    man + Off::kRemoMan_InsListHead);
                const auto* node = head ? *reinterpret_cast<const std::uint8_t* const*>(head) : nullptr;
                const auto* ins =
                    node ? *reinterpret_cast<const std::uint8_t* const*>(node + 0x10) : nullptr;
                const auto* wrap = ins ? *reinterpret_cast<const std::uint8_t* const*>(
                                             ins + Off::kRemoIns_PlayerWrapPtr)
                                       : nullptr;
                const auto* mp = wrap ? *reinterpret_cast<const std::uint8_t* const*>(
                                            wrap + Off::kPlayerWrap_PlayerPtr)
                                      : nullptr;
                if (mp) {
                    s.cut_count = *reinterpret_cast<const std::int32_t*>(mp + Off::kMoviePlayer_CutCount);
                    s.cut_idx = *reinterpret_cast<const std::int32_t*>(mp + Off::kMoviePlayer_CutIdx);
                    const auto* const* cuts = *reinterpret_cast<const std::uint8_t* const* const*>(
                        mp + Off::kMoviePlayer_CutsArray);
                    if (cuts && s.cut_idx >= 0 && s.cut_idx < s.cut_count && s.cut_count <= 256) {
                        if (const auto* cut = cuts[s.cut_idx]) {
                            s.cur_frame = *reinterpret_cast<const float*>(cut + Off::kCut_CurFrame);
                            s.prev_frame = *reinterpret_cast<const float*>(cut + Off::kCut_PrevFrame);
                        }
                    }
                }
            }
        }
    }

    return s;
}

inline void MaybeLogFrame(std::uint64_t image_base, std::uint64_t seq, float measured_s,
                          float dt_s, double debt_s, std::uint8_t prev_reset_273,
                          std::uint8_t skip_270) noexcept {
    if (!TraceEnabled()) return;

    const RemoFrameSnapshot s = SnapshotState(image_base);
    const bool active_now = (s.remo_flags != 0u) || (s.fade3_cur > 0.001f) ||
                            (s.fade4_cur > 0.001f) || (s.max_other_alpha > 0.001f) ||
                            (prev_reset_273 != 0u);
    static int tail_frames = 0;
    if (active_now) {
        tail_frames = 15;
    } else if (tail_frames > 0) {
        --tail_frames;
    } else {
        return;
    }

    // Limit total lines per session so long cutscenes never bloat logs (>4000 lines).
    static std::uint32_t logged = 0;
    if (logged >= 4000u) return;
    ++logged;

    std::printf(
        "[BB-REMO-TRACE] seq=%llu meas=%.3fms dt=%.3fms debt=%.3fms r273=%u s270=%u b2=%u "
        "rflg=0x%02x cut=%d/%d cf=%.3f pf=%.3f tm=%d exp=%.3f ae=%u "
        "f3=%.3f/%.3f/%.3f f4=%.3f/%.3f/%.3f fo=%d:%.3f\n",
        static_cast<unsigned long long>(seq), double(measured_s) * 1e3, double(dt_s) * 1e3,
        debt_s * 1e3, unsigned(prev_reset_273), unsigned(skip_270), unsigned(s.gfx_skip_b2),
        unsigned(s.remo_flags), s.cut_idx, s.cut_count, double(s.cur_frame), double(s.prev_frame),
        s.tonemap_id, double(s.yebis_exposure), s.yebis_auto_exp, double(s.fade3_cur),
        double(s.fade3_dst), double(s.fade3_rem), double(s.fade4_cur), double(s.fade4_dst),
        double(s.fade4_rem), s.max_other_layer, double(s.max_other_alpha));
    if ((logged & 0x3fu) == 0u) {
        std::fflush(nullptr);
    }
}

} // namespace BbRemoSeam

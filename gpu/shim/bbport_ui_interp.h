// SPDX-License-Identifier: GPL-2.0-or-later
// High-FPS smooth Scaleform GFx 4 UI animation interpolator & HUD gauge FPS-invariance core.
//
// Sealed static eboot.bin (Bloodborne 1.09 / CUSA03173) Scaleform GFx 4 layout & hooks:
//   - MovieImpl::Advance          (0x00020f00): float(MovieImpl*, float dt, u32 catchUp, u8 capture)
//   - MovieImpl::AdvanceFrame     (0x000227c0): void(MovieImpl*, u8 nextFrame, float framePos)
//   - MovieImpl::Capture          (0x00021a70): void(MovieImpl*, u8 wait) [call site 0x000219ba]
//   - MovieImpl::~MovieImpl       (0x0001dee0): void(MovieImpl*)
//   - Render::Entry::Destroy      (0x00082790): void(SfEntry*)
//   - Render::Entry::GetWritableData (0x00082a70): SfNodeData*(SfEntry*, u32 changeBits)
//   - Render::TreeNode::SetMatrix (0x000de6a0): void(SfEntry*, const SfMatrix2F*)
//   - HudGauge::Update            (0x01b58510): void(HudGaugeObj*, const HudGaugeInput*, float dt)
//
// Design invariant:
//   Outside the ~5 us MovieImpl::Capture() call at 0x219ba, every Render::TreeNode in every
//   MovieImpl ALWAYS holds its exact unmodified canonical PS4 Matrix2F and Cxform.
//   Newly-created entries carry Change_Created (0x80000000) in entry->pChange->change_bits and
//   are excluded on their spawn frame so newly-placed sprites never slide from (0, 0).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace BbUiInterp {

// ============================================================================
// Verified Scaleform GFx 4 Binary Structures & Offsets (eboot.bin 1.09)
// ============================================================================

namespace Vma {
inline constexpr std::uint64_t kMovieImplDtor        = 0x0001dee0ULL;
inline constexpr std::uint64_t kMovieImplAdvance     = 0x00020f00ULL;
inline constexpr std::uint64_t kAdvanceCallCapture   = 0x000219baULL;
inline constexpr std::uint64_t kMovieImplCapture     = 0x00021a70ULL;
inline constexpr std::uint64_t kMovieImplAdvanceFrm  = 0x000227c0ULL;
inline constexpr std::uint64_t kEntryDestroy         = 0x00082790ULL;
inline constexpr std::uint64_t kEntryGetWritableData = 0x00082a70ULL;
inline constexpr std::uint64_t kTreeNodeSetMatrix    = 0x000de6a0ULL;
inline constexpr std::uint64_t kHudGaugeUpdate       = 0x01b58510ULL;
} // namespace Vma

namespace SfOffsets {
// Scaleform::GFx::MovieImpl
inline constexpr std::size_t kMovieTreeRoot      = 0x0088; // SfEntry*
inline constexpr std::size_t kMovieTimeRemainder = 0x0270; // float
inline constexpr std::size_t kMovieFrameTime     = 0x0274; // float (1/30 or 1/24)
inline constexpr std::size_t kMovieRenderContext = 0x5350; // Scaleform::Render::ContextImpl

// Scaleform::Render::ContextImpl::EntryPage (4 KiB aligned)
inline constexpr std::size_t kEntryPageSnapshot    = 0x18; // SfSnapshot*
inline constexpr std::size_t kEntryPageWriteSnapPg = 0x20; // SfSnapshotPage*
inline constexpr std::size_t kEntryPageFirstEntry  = 0x38; // Entry[72], sizeof(Entry) == 0x38
inline constexpr std::size_t kEntryStride          = 0x38;
inline constexpr std::size_t kEntriesPerPage       = 72;

// Scaleform::Render::ContextImpl::Snapshot
inline constexpr std::size_t kSnapshotContext = 0x10; // ContextImpl*

// Scaleform::Render::ContextImpl::SnapshotPage
inline constexpr std::size_t kSnapPageDataArray = 0x28; // SfNodeData* pData[72] (bit 0 = destroyed)

// Scaleform::Render::TreeNode::NodeData
inline constexpr std::size_t kNodeDataFlags  = 0x0a; // uint16_t
inline constexpr std::size_t kNodeDataMatrix = 0x10; // SfMatrix2F (32 bytes)
inline constexpr std::size_t kNodeDataCxform = 0x50; // SfCxform (32 bytes, 16-byte aligned)

// NodeData::Flags bits
inline constexpr std::uint16_t kNodeFlagVisible = 0x0001u;
inline constexpr std::uint16_t kNodeFlagIs3D    = 0x0200u;

// EntryChange::ChangeBits flags (verified against CreateEntry 0x84a29 & GetWritableData callers)
inline constexpr std::uint32_t kChangeMatrix   = 0x00000001u;
inline constexpr std::uint32_t kChangeCxform   = 0x00000002u;
inline constexpr std::uint32_t kChangeVisible  = 0x00000004u;
inline constexpr std::uint32_t kChangeMatrix3D = 0x00002000u;
inline constexpr std::uint32_t kChangeCreated  = 0x80000000u;
} // namespace SfOffsets

struct alignas(16) SfMatrix2F {
    // [0][0..3] = {sx, shx, 0, tx_twips}; [1][0..3] = {shy, sy, 0, ty_twips}
    // Units: Scaleform twips (1 stage pixel = 20.0f twips).
    float m[2][4]{
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
    };
};
static_assert(sizeof(SfMatrix2F) == 32);
static_assert(alignof(SfMatrix2F) == 16);

struct alignas(16) SfCxform {
    // [0][0..3] = {mulR, mulG, mulB, mulA}; [1][0..3] = {addR, addG, addB, addA}
    float m[2][4]{
        {1.0f, 1.0f, 1.0f, 1.0f},
        {0.0f, 0.0f, 0.0f, 0.0f},
    };
};
static_assert(sizeof(SfCxform) == 32);
static_assert(alignof(SfCxform) == 16);

struct SfEntryChange {
    void*         node        = nullptr; // +0x00
    std::uint32_t change_bits = 0;       // +0x08
    std::uint32_t pad0c       = 0;       // +0x0c
};
static_assert(sizeof(SfEntryChange) == 0x10);
static_assert(offsetof(SfEntryChange, change_bits) == 0x08);

// Exact HUD Gauge input structure passed in %rsi to 0x01b58510 (verified all %rsi loads).
struct HudGaugeInput {
    std::int32_t cur_val;        // +0x00: actual HP / Stamina / Boss HP
    std::int32_t rally_override; // +0x04: >= 0 explicit rally/secondary value; < 0 yellow drain mode
    std::int32_t max_val;        // +0x08: maximum HP / Stamina / Boss HP
    std::int32_t min_len;        // +0x0c
    std::int32_t max_len;        // +0x10
    std::uint8_t flag_14;        // +0x14
    std::uint8_t pad_15[3];      // +0x15
};
static_assert(sizeof(HudGaugeInput) == 0x18);
static_assert(offsetof(HudGaugeInput, cur_val) == 0x00);
static_assert(offsetof(HudGaugeInput, rally_override) == 0x04);
static_assert(offsetof(HudGaugeInput, max_val) == 0x08);
static_assert(offsetof(HudGaugeInput, flag_14) == 0x14);

// Verified fields inside Bloodborne's HUD Gauge object (%rdi at 0x01b58510).
namespace HudGaugeOffsets {
inline constexpr std::size_t kLastRenderedCur = 0x108; // int32_t
inline constexpr std::size_t kLastRenderedYel = 0x10c; // int32_t
inline constexpr std::size_t kLastRenderedMax = 0x110; // int32_t (< 0 => uninitialized)
inline constexpr std::size_t kPrevInputVal    = 0x120; // int32_t
inline constexpr std::size_t kAnimCurVal      = 0x124; // int32_t
inline constexpr std::size_t kYellowVal       = 0x128; // int32_t
inline constexpr std::size_t kHoldTimer       = 0x12c; // float (seconds, counts down by dt)
inline constexpr std::size_t kPrevMaxVal      = 0x130; // int32_t
} // namespace HudGaugeOffsets

// ============================================================================
// Pure Mathematical & Heuristic Helpers (Header-Testable, Zero Guest Dependencies)
// ============================================================================

// Safe teleport cutoff across all 103 Bloodborne .gfx files:
//   99th percentile genuine animation step = 16.1 px (322 twips).
//   Smallest setup/tab snap teleport = 91.1 px (1822 twips, inventory.gfx & fe.gfx F1->F2).
inline constexpr float kMaxSmoothTranslateTwips = 1600.0f; // 80.0 stage pixels
inline constexpr float kMaxSmoothLinearDelta    = 0.55f;   // 2x2 scale/shear step limit
inline constexpr float kMaxSmoothCxMulDelta     = 0.65f;   // Covers 2-frame fades & fe.gfx +0.301 glow, blocks 0->1 cuts
inline constexpr float kMaxSmoothCxAddDelta     = 180.0f;  // Additive RGB/A tint step (Scaleform range [-255, 255] or [-1, 1])
inline constexpr float kCompareEps              = 1e-5f;

inline bool IsFiniteMatrix2F(const SfMatrix2F& m) noexcept {
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!std::isfinite(m.m[r][c])) {
                return false;
            }
        }
    }
    return true;
}

inline bool IsFiniteCxform(const SfCxform& c) noexcept {
    for (int r = 0; r < 2; ++r) {
        for (int col = 0; col < 4; ++col) {
            if (!std::isfinite(c.m[r][col])) {
                return false;
            }
        }
    }
    return true;
}

inline bool Matrix2FEqual(const SfMatrix2F& a, const SfMatrix2F& b) noexcept {
    // Compare all active 2D affine entries: [0][0,1,3] and [1][0,1,3].
    return std::fabs(a.m[0][0] - b.m[0][0]) <= kCompareEps &&
           std::fabs(a.m[0][1] - b.m[0][1]) <= kCompareEps &&
           std::fabs(a.m[0][3] - b.m[0][3]) <= kCompareEps &&
           std::fabs(a.m[1][0] - b.m[1][0]) <= kCompareEps &&
           std::fabs(a.m[1][1] - b.m[1][1]) <= kCompareEps &&
           std::fabs(a.m[1][3] - b.m[1][3]) <= kCompareEps;
}

inline bool CxformEqual(const SfCxform& a, const SfCxform& b) noexcept {
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (std::fabs(a.m[r][c] - b.m[r][c]) > kCompareEps) {
                return false;
            }
        }
    }
    return true;
}

/// Returns true when the engine is running significantly faster than the movie's authored SWF rate
/// (e.g. > ~35 FPS for a 30 FPS .gfx), so sub-frame interpolation adds smoothness without lag.
inline bool ShouldInterpolateFrame(float dt, float frame_time) noexcept {
    if (!std::isfinite(dt) || !std::isfinite(frame_time)) {
        return false;
    }
    if (dt <= 0.0f || frame_time <= 1e-5f) {
        return false;
    }
    return dt < frame_time * 0.85f;
}

/// Computes clamped [0, 1] interpolation factor from MovieImpl::TimeRemainder / FrameTime.
inline float ComputeSubframeAlpha(float time_remainder, float frame_time) noexcept {
    if (!std::isfinite(time_remainder) || !std::isfinite(frame_time) || frame_time <= 1e-5f) {
        return 1.0f;
    }
    return std::clamp(time_remainder / frame_time, 0.0f, 1.0f);
}

/// Rejects setup teleports (e.g. fe.gfx F1->F2 110 px jump, inventory tab snaps), NaNs,
/// mirror/determinant sign flips, and huge scale jumps.
inline bool IsSmoothMatrixStep(const SfMatrix2F& prev, const SfMatrix2F& curr) noexcept {
    if (!IsFiniteMatrix2F(prev) || !IsFiniteMatrix2F(curr)) {
        return false;
    }
    const float dx = curr.m[0][3] - prev.m[0][3];
    const float dy = curr.m[1][3] - prev.m[1][3];
    if (dx * dx + dy * dy > kMaxSmoothTranslateTwips * kMaxSmoothTranslateTwips) {
        return false;
    }
    const float d00 = std::fabs(curr.m[0][0] - prev.m[0][0]);
    const float d01 = std::fabs(curr.m[0][1] - prev.m[0][1]);
    const float d10 = std::fabs(curr.m[1][0] - prev.m[1][0]);
    const float d11 = std::fabs(curr.m[1][1] - prev.m[1][1]);
    const float max_lin = std::max(std::max(d00, d01), std::max(d10, d11));
    if (max_lin > kMaxSmoothLinearDelta) {
        return false;
    }
    const float det_prev = prev.m[0][0] * prev.m[1][1] - prev.m[0][1] * prev.m[1][0];
    const float det_curr = curr.m[0][0] * curr.m[1][1] - curr.m[0][1] * curr.m[1][0];
    // Reject reflection/sign flips (allow exact 0 on scale-from-zero pop-ins).
    if (det_prev * det_curr < -1e-6f) {
        return false;
    }
    return true;
}

/// Rejects instant 0->1 binary visibility hacks via alpha while smoothly passing all real fades
/// (ingametop 0.168/step, fe.gfx glow flash 0.301/step, 2-frame fades 0.50/step).
inline bool IsSmoothCxformStep(const SfCxform& prev, const SfCxform& curr) noexcept {
    if (!IsFiniteCxform(prev) || !IsFiniteCxform(curr)) {
        return false;
    }
    for (int c = 0; c < 4; ++c) {
        if (std::fabs(curr.m[0][c] - prev.m[0][c]) > kMaxSmoothCxMulDelta) {
            return false;
        }
        if (std::fabs(curr.m[1][c] - prev.m[1][c]) > kMaxSmoothCxAddDelta) {
            return false;
        }
    }
    return true;
}

/// Interpolates two 2D affine Scaleform matrices.
/// Fast linear component blend for pure scale+translate (100% of stock Bloodborne .gfx assets);
/// automatic shortest-arc polar/TRS decomposition whenever rotation/shear terms are present so
/// rotating elements (or mods) never shrink at alpha = 0.5.
inline SfMatrix2F LerpMatrix2F(const SfMatrix2F& a, const SfMatrix2F& b, float alpha) noexcept {
    const float t = std::clamp(alpha, 0.0f, 1.0f);
    SfMatrix2F out = b;
    out.m[0][2] = a.m[0][2] + (b.m[0][2] - a.m[0][2]) * t;
    out.m[1][2] = a.m[1][2] + (b.m[1][2] - a.m[1][2]) * t;
    out.m[0][3] = a.m[0][3] + (b.m[0][3] - a.m[0][3]) * t;
    out.m[1][3] = a.m[1][3] + (b.m[1][3] - a.m[1][3]) * t;

    const bool has_rot_or_shear =
        std::fabs(a.m[0][1]) > 1e-5f || std::fabs(a.m[1][0]) > 1e-5f ||
        std::fabs(b.m[0][1]) > 1e-5f || std::fabs(b.m[1][0]) > 1e-5f;
    if (!has_rot_or_shear) {
        out.m[0][0] = a.m[0][0] + (b.m[0][0] - a.m[0][0]) * t;
        out.m[0][1] = 0.0f;
        out.m[1][0] = 0.0f;
        out.m[1][1] = a.m[1][1] + (b.m[1][1] - a.m[1][1]) * t;
        return out;
    }

    // 2D QR / polar-like decomposition for general non-degenerate 2x2 matrices:
    //   column 0 = (m00, m10) = sx * (cos th, sin th)
    //   column 1 = (m01, m11) = shear * col0_unit + sy * (-sin th, cos th)
    const float sx_a = std::hypot(a.m[0][0], a.m[1][0]);
    const float sx_b = std::hypot(b.m[0][0], b.m[1][0]);
    if (sx_a < 1e-5f || sx_b < 1e-5f) {
        // Degenerate zero-scale start/end: safe linear blend.
        out.m[0][0] = a.m[0][0] + (b.m[0][0] - a.m[0][0]) * t;
        out.m[0][1] = a.m[0][1] + (b.m[0][1] - a.m[0][1]) * t;
        out.m[1][0] = a.m[1][0] + (b.m[1][0] - a.m[1][0]) * t;
        out.m[1][1] = a.m[1][1] + (b.m[1][1] - a.m[1][1]) * t;
        return out;
    }

    const float th_a = std::atan2(a.m[1][0], a.m[0][0]);
    const float th_b = std::atan2(b.m[1][0], b.m[0][0]);
    constexpr float kPi = 3.14159265358979323846f;
    float dth = th_b - th_a;
    if (dth > kPi) {
        dth -= 2.0f * kPi;
    } else if (dth < -kPi) {
        dth += 2.0f * kPi;
    }
    const float th = th_a + dth * t;
    const float ct = std::cos(th);
    const float st = std::sin(th);

    const float ux_a = a.m[0][0] / sx_a;
    const float uy_a = a.m[1][0] / sx_a;
    const float sh_a = ux_a * a.m[0][1] + uy_a * a.m[1][1];
    const float sy_a = -uy_a * a.m[0][1] + ux_a * a.m[1][1];

    const float ux_b = b.m[0][0] / sx_b;
    const float uy_b = b.m[1][0] / sx_b;
    const float sh_b = ux_b * b.m[0][1] + uy_b * b.m[1][1];
    const float sy_b = -uy_b * b.m[0][1] + ux_b * b.m[1][1];

    const float sx = sx_a + (sx_b - sx_a) * t;
    const float sy = sy_a + (sy_b - sy_a) * t;
    const float sh = sh_a + (sh_b - sh_a) * t;

    out.m[0][0] = sx * ct;
    out.m[1][0] = sx * st;
    out.m[0][1] = sh * ct - sy * st;
    out.m[1][1] = sh * st + sy * ct;
    return out;
}

inline SfCxform LerpCxform(const SfCxform& a, const SfCxform& b, float alpha) noexcept {
    const float t = std::clamp(alpha, 0.0f, 1.0f);
    SfCxform out{};
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 4; ++c) {
            out.m[r][c] = a.m[r][c] + (b.m[r][c] - a.m[r][c]) * t;
        }
    }
    return out;
}

// ============================================================================
// Pure FPS-Invariant HUD Gauge State Stepper (0x01b58510 Half-1 Exact Mirror)
// ============================================================================

struct HudGaugeState {
    std::int32_t prev_input_val = 0; // +0x120
    std::int32_t anim_cur_val   = 0; // +0x124 (main red/green bar)
    std::int32_t yellow_val     = 0; // +0x128 (secondary yellow/orange bar)
    float        hold_timer     = 0.0f; // +0x12c (seconds)
    std::int32_t prev_max_val   = 0; // +0x130
};

struct HudGaugeFracAccum {
    float rem_heal   = 0.0f;
    float rem_yellow = 0.0f;
};

struct HudGaugeStepResult {
    std::int32_t out_anim_val   = 0;
    std::int32_t out_yellow_val = 0;
};

/// Advances Bloodborne's HUD HP / Stamina / Boss gauge state (exact mirror of 0x1b58541..0x1b586e4)
/// with FPS-invariant fractional accumulation for both the heal fill-up (max_val / 5 per 30 Hz
/// frame) and yellow damage-delay drain (max_val / 45 per 30 Hz frame).
/// At dt = 1/30 s, produces bit-for-bit identical integer progression to stock PS4 30 FPS.
inline HudGaugeStepResult StepHudGaugeFpsInvariant(HudGaugeState& st, HudGaugeFracAccum& frac,
                                                   const HudGaugeInput& in, float dt) noexcept {
    const std::int32_t max_val = in.max_val;
    std::int32_t old_prev = st.prev_input_val;

    // 0x1b58552..0x1b585f6: max_val changed -> clamp prev_input_val and anim_cur_val into [0, max].
    if (max_val != st.prev_max_val) {
        old_prev = (old_prev < 0) ? 0 : std::min(old_prev, max_val);
        st.prev_input_val = old_prev;
        st.anim_cur_val = (st.anim_cur_val < 0) ? 0 : std::min(st.anim_cur_val, max_val);
        st.prev_max_val = max_val;
    }

    const std::int32_t target_cur = in.cur_val;
    std::int32_t anim_val = st.anim_cur_val;

    // 0x1b58601..0x1b58662: main bar update (instant on drop/normal change, smooth fill if anim < target).
    const float frames_30hz = std::clamp(dt * 30.0f, 0.0f, 4.0f);
    bool snapped_main = false;
    if (target_cur != old_prev) {
        st.prev_input_val = target_cur;
        if (anim_val >= old_prev) {
            anim_val = target_cur;
            st.anim_cur_val = anim_val;
            frac.rem_heal = 0.0f;
            snapped_main = true;
        }
    }
    if (!snapped_main) {
        const std::int32_t heal_diff = target_cur - anim_val;
        if (heal_diff > 0) {
            const float step_30hz = static_cast<float>(std::max<std::int32_t>(1, max_val / 5));
            frac.rem_heal += step_30hz * frames_30hz;
            const auto step = static_cast<std::int32_t>(frac.rem_heal);
            frac.rem_heal -= static_cast<float>(step);
            if (step > 0) {
                anim_val = (heal_diff <= step) ? target_cur : (anim_val + step);
            }
            if (anim_val >= target_cur) {
                frac.rem_heal = 0.0f;
            }
            st.anim_cur_val = anim_val;
            st.hold_timer = 1.0f;
        } else {
            frac.rem_heal = 0.0f;
        }
    }

    // 0x1b58662..0x1b586e4: secondary yellow/orange bar update.
    std::int32_t yellow_out = target_cur;
    if (in.rally_override >= 0) {
        // Explicit orange Rally bar (or caller-driven secondary gauge).
        st.yellow_val = in.rally_override;
        yellow_out = in.rally_override;
        frac.rem_yellow = 0.0f;
    } else {
        std::int32_t yel = st.yellow_val;
        if (anim_val > yel) {
            yel = anim_val;
            st.yellow_val = yel;
            frac.rem_yellow = 0.0f;
        }
        if (st.hold_timer > 0.0f) {
            st.hold_timer -= dt;
        }
        if (st.hold_timer > 0.0f) {
            yellow_out = yel;
            frac.rem_yellow = 0.0f;
        } else {
            const std::int32_t drain_diff = yel - target_cur;
            if (drain_diff <= 0) {
                st.yellow_val = target_cur;
                yellow_out = target_cur;
                frac.rem_yellow = 0.0f;
            } else {
                const float step_30hz = static_cast<float>(std::max<std::int32_t>(1, max_val / 45));
                frac.rem_yellow += step_30hz * frames_30hz;
                const auto step = static_cast<std::int32_t>(frac.rem_yellow);
                frac.rem_yellow -= static_cast<float>(step);
                if (step >= drain_diff) {
                    st.yellow_val = target_cur;
                    yellow_out = target_cur;
                    frac.rem_yellow = 0.0f;
                } else {
                    if (step > 0) {
                        yel -= step;
                    }
                    st.yellow_val = yel;
                    yellow_out = yel;
                }
            }
        }
    }

    return HudGaugeStepResult{anim_val, yellow_out};
}

// ============================================================================
// Runtime Hook Interface (implemented in bbport_ui_interp.cpp)
// ============================================================================

/// Returns true if high-FPS smooth UI animation & HUD gauge pacing is currently enabled.
bool Enabled() noexcept;

/// Installs Scaleform GFx sub-frame interpolator & HUD gauge hooks into Bloodborne's guest image.
/// Safe no-op when BB_UI_INTERP=0 at startup (or if prologue verification fails).
void PatchImage(unsigned char* image, std::uint64_t size);

/// Notifies the interpolator that a Scaleform GFx::MovieImpl is being destroyed (called from
/// GameEngine_Scaleform_MovieDtor and our MovieImpl::~MovieImpl fallback hook).
void OnMovieDestroyed(void* movie) noexcept;

/// Diagnostics counters for overlay / shutdown logging.
struct Stats {
    std::uint64_t movies_tracked     = 0;
    std::uint64_t interpolated_nodes = 0;
    std::uint64_t skipped_teleports  = 0;
    std::uint64_t cpp_yields         = 0;
    std::uint64_t gauge_steps_fixed  = 0;
};
Stats GetStats() noexcept;

} // namespace BbUiInterp

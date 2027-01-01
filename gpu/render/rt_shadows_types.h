// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3A (v1.3.9-beta): Hardware Ray-Traced Shadows (`VK_KHR_ray_query`) — Shared CPU/GPU Contracts.
//
// Pure C++20 header (zero Vulkan dependencies) shared across:
//   - `gpu/render/vk_rt_shadows.{h,cpp}` (`VkRtShadowsPass`: Hybrid CSM+RT Moon + Unlimited Local
//     Point/Spot RT Shadows + Unified 16-bit-history SVGF Edge-Stopping Denoiser)
//   - `gpu/render/shaders/rt_shadows_{moon,local,temporal,atrous}.comp` (exact std140 ABI)
//   - `gpu/shim/bb_overlay_telemetry_hud.cpp` (F9 `RT Shadows` telemetry row)
//   - `tests/test_rt_shadows.cpp` (pure-CPU contract + live Vulkan VVL tests)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "common/types.h"

namespace Vulkan {

/// Player-facing RT Shadows quality preset (`Off = 0` default -> 0.00 ms / 0 B VRAM).
enum class RtShadowsMode : u8 {
    Off = 0,
    Low = 1,    ///< Quarter-rate 2x2 Bayer (0.25x) Hybrid Moon + Local RIS + 2-pass 5-tap SVGF
    Medium = 2, ///< Half-width 2x1 Checkerboard (0.50x) Hybrid Moon + Local RIS + 2-pass 5-tap SVGF
    High = 3,   ///< Full-res 1x1 (1.00x) Hybrid Moon + Local Top-1 (+30% RIS 2nd ray) + 3-pass 5-tap SVGF
};

/// Standardized Developer Debug visualization modes for RT Shadows (`Insert -> Developer Debug`).
enum class RtShadowsDebugMode : u8 {
    Off = 0,      ///< Normal gameplay composite
    Final = 1,    ///< Crisp final composite (skips DoF)
    Split = 2,    ///< Split screen: Left = Vanilla Shadows | Right = RT Shadows (2px divider)
    MoonVis = 3,  ///< Visualize denoised Moon RT shadow visibility [0..1]
    LocalVis = 4, ///< Visualize denoised Local Light RT shadow visibility [0..1]
};

/// Default TLAS cross-fade range for Moon shadows (matches `kRtTlasRadiusMeters = 192 m`).
inline constexpr float kRtShadowMoonFadeStartM = 172.0f;
inline constexpr float kRtShadowMoonFadeEndM = 190.0f;

/// Default Moon angular half-angle tangent (~0.71 deg full lunar disk: razor-sharp boot contact,
/// velvety pillar softness, and crisp Gothic clockwork silhouettes across Astral Clocktower).
inline constexpr float kRtShadowMoonTanHalfAngle = 0.0062f;

/// Total persistent per-pixel target footprint across all 14 RT Shadows render targets:
///   - Moon:  raw(2) + atrous(2) + hist[2](4*2) + meta[2](2*2) = 16 B/px
///   - Local: raw(2) + atrous(2) + hist[2](4*2) + meta[2](2*2) = 16 B/px
///   - Gbuf:  gbuf_hist[2](4*2)                                =  8 B/px
///   - Total = 40 B/px -> 140.63 MiB at 2560x1440 (<= 150 MiB target with 100% 16-bit FP16 history).
inline constexpr u64 kRtShadowMoonTargetBytesPerPixel = 24ULL;
inline constexpr u64 kRtShadowTargetBytesPerPixel = 40ULL;

/// Parses `BB_RT_SHADOWS` environment override:
///   - unset / empty -> `-1` (follow user setting / `bbport.ini`, default `Off`)
///   - `0` / `off` / `false` -> `0` (hard kill-switch: forces Off)
///   - `1` / `low` -> `1` (`Low`, 0.25x)
///   - `2` / `medium` / `on` -> `2` (`Medium`, 0.50x)
///   - `3` / `high` -> `3` (`High`, 1.00x)
[[nodiscard]] inline int ParseRtShadowsEnvOverride(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (raw[0] == '0' || raw[0] == 'f' || raw[0] == 'F' ||
        ((raw[0] == 'o' || raw[0] == 'O') && (raw[1] == 'f' || raw[1] == 'F'))) {
        return 0;
    }
    if (raw[0] == '3' || raw[0] == 'h' || raw[0] == 'H') {
        return 3;
    }
    if (raw[0] == '2' || raw[0] == 'm' || raw[0] == 'M' || raw[0] == 't' || raw[0] == 'T' ||
        ((raw[0] == 'o' || raw[0] == 'O') && (raw[1] == 'n' || raw[1] == 'N'))) {
        return 2;
    }
    if (raw[0] == '1' || raw[0] == 'l' || raw[0] == 'L') {
        return 1;
    }
    return -1;
}

/// Parses boolean diagnostic env override (`0`/`false`/`off` -> false, `1`/`true`/`on` -> true).
[[nodiscard]] inline bool ParseRtBoolEnv(const char* raw, bool default_val) noexcept {
    if (!raw || raw[0] == '\0') {
        return default_val;
    }
    if (raw[0] == '0' || raw[0] == 'f' || raw[0] == 'F' ||
        ((raw[0] == 'o' || raw[0] == 'O') && (raw[1] == 'f' || raw[1] == 'F'))) {
        return false;
    }
    if (raw[0] == '1' || raw[0] == 't' || raw[0] == 'T' ||
        ((raw[0] == 'o' || raw[0] == 'O') && (raw[1] == 'n' || raw[1] == 'N'))) {
        return true;
    }
    return default_val;
}

/// Parses `BB_RT_LOCAL_MAX_RAYS` override (`1` or `2`; unset/invalid -> `0` = use preset default).
[[nodiscard]] inline u32 ParseRtLocalMaxRaysEnv(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return 0u;
    }
    if (raw[0] == '1') {
        return 1u;
    }
    if (raw[0] == '2') {
        return 2u;
    }
    return 0u;
}

/// Packs normalized penumbra hit distance `h` (`< 0` = no hit, `[0..1]` = hit) into an 8-bit UNORM
/// value (`0` = no-hit sentinel, `1..255` = linear `[0..1]` with `1/254` resolution).
[[nodiscard]] inline u8 PackRtHitNormU8(float hit_norm) noexcept {
    if (!(hit_norm >= 0.0f)) {
        return 0u;
    }
    const float clamped = std::clamp(hit_norm, 0.0f, 1.0f);
    return static_cast<u8>(1u + static_cast<u32>(std::lround(clamped * 254.0f)));
}

/// Unpacks an 8-bit UNORM hit-norm code back to `-1.0f` (no hit) or `[0.0f..1.0f]`.
[[nodiscard]] inline float UnpackRtHitNormU8(u8 code) noexcept {
    if (code == 0u) {
        return -1.0f;
    }
    return std::clamp(static_cast<float>(code - 1u) / 254.0f, 0.0f, 1.0f);
}

/// Computes effective max RT-shadowed local rays traced per active pixel for a given `RtShadowsMode`:
///   - `Medium`: 1 blue-noise RIS ray per half-width checkerboard pixel (`0.5` rays/px screen avg)
///   - `High`:   1 deterministic Top-1 ray + conditional 2nd RIS ray when secondary lights contribute
///               `>= 30%` of primary light (single `rayQueryEXT` loop, zero SASS spill)
[[nodiscard]] constexpr u32 RtShadowsMaxLocalRaysPerPixel(RtShadowsMode mode) noexcept {
    switch (mode) {
    case RtShadowsMode::Low:
    case RtShadowsMode::Medium:
        return 1u;
    case RtShadowsMode::High:
        return 2u;
    case RtShadowsMode::Off:
    default:
        return 0u;
    }
}

/// Computes physical flame emitter radius (meters) and safe lamp-housing pull-back margin (meters)
/// for a Bloodborne local light of influence radius `light_radius` (meters).
inline void ComputeRtLocalEmitterParams(float light_radius, bool is_spot, float& out_src_radius,
                                        float& out_tmax_margin) noexcept {
    const float r = std::clamp(light_radius, 0.5f, 40.0f);
    if (is_spot) {
        out_src_radius = std::clamp(0.020f + r * 0.0020f, 0.020f, 0.055f);
        out_tmax_margin = std::clamp(0.120f + r * 0.0080f, 0.120f, 0.240f);
    } else {
        out_src_radius = std::clamp(0.022f + r * 0.0025f, 0.022f, 0.065f);
        out_tmax_margin = std::clamp(0.220f + r * 0.0100f, 0.220f, 0.360f);
    }
}

/// Pure-CPU reference for extracting world-space Moon direction `L_ws` from row-major
/// `M_view2csm = M_clip2csm * M_proj` (rows `sm0..3`, `pr0..3`) and camera `inv_view` 3x4 rows.
[[nodiscard]] inline bool ExtractMoonDirWorldFromCsm(const float sm2[4], const float sm3[4],
                                                     const float pr0[4], const float pr1[4],
                                                     const float pr2[4], const float pr3[4],
                                                     const float inv_view_rows[12],
                                                     float out_l_ws[3]) noexcept {
    float vr2[4]{};
    float vr3[4]{};
    for (int c = 0; c < 4; ++c) {
        vr2[c] = sm2[0] * pr0[c] + sm2[1] * pr1[c] + sm2[2] * pr2[c] + sm2[3] * pr3[c];
        vr3[c] = sm3[0] * pr0[c] + sm3[1] * pr1[c] + sm3[2] * pr2[c] + sm3[3] * pr3[c];
    }
    if (std::fabs(vr3[3]) < 1e-6f) {
        return false;
    }
    const float inv_w = 1.0f / vr3[3];
    const float zx = vr2[0] * inv_w;
    const float zy = vr2[1] * inv_w;
    const float zz = vr2[2] * inv_w;
    const float zlen2 = zx * zx + zy * zy + zz * zz;
    if (!(zlen2 > 1e-12f) || !std::isfinite(zlen2)) {
        return false;
    }
    const float inv_zlen = 1.0f / std::sqrt(zlen2);
    const float lvx = -zx * inv_zlen;
    const float lvy = -zy * inv_zlen;
    const float lvz = -zz * inv_zlen;

    const float wx = inv_view_rows[0] * lvx + inv_view_rows[1] * lvy + inv_view_rows[2] * lvz;
    const float wy = inv_view_rows[4] * lvx + inv_view_rows[5] * lvy + inv_view_rows[6] * lvz;
    const float wz = inv_view_rows[8] * lvx + inv_view_rows[9] * lvy + inv_view_rows[10] * lvz;
    const float wlen2 = wx * wx + wy * wy + wz * wz;
    if (!(wlen2 > 1e-12f) || !std::isfinite(wlen2)) {
        return false;
    }
    const float inv_wlen = 1.0f / std::sqrt(wlen2);
    out_l_ws[0] = wx * inv_wlen;
    out_l_ws[1] = wy * inv_wlen;
    out_l_ws[2] = wz * inv_wlen;
    return true;
}

/// 128-byte std140 UBO for `rt_shadows_moon.comp`.
struct alignas(16) RtShadowsMoonUbo {
    float inv_view_row0[4]{1.0f, 0.0f, 0.0f, 0.0f}; ///< +0x00
    float inv_view_row1[4]{0.0f, 1.0f, 0.0f, 0.0f}; ///< +0x10
    float inv_view_row2[4]{0.0f, 0.0f, 1.0f, 0.0f}; ///< +0x20
    float cur_proj[4]{1.0f, -1.0f, 1.0f, 0.0f};     ///< +0x30: SsrCameraSnapshot::proj
    u32 width{0u};                                  ///< +0x40
    u32 height{0u};                                 ///< +0x44
    u32 frame_idx{0u};                              ///< +0x48
    u32 flags{0u}; ///< +0x4c: b0=bindless, b1=y_flip, b2=ssbo_csm, b3=override, b4=z_neg, b5=cb, b6=cutout_opq, b7=no_trace, b8=hybrid_csm
    u32 b0_dword_offset{0u};                        ///< +0x50: cbPerScene offset in ssbo_1
    u32 b1_dword_offset{0u};                        ///< +0x54: cbSceneParam offset in ssbo_2
    float tan_half_angle{kRtShadowMoonTanHalfAngle};///< +0x58
    float max_dist{kRtShadowMoonFadeEndM};          ///< +0x5c
    float override_moon_dir[4]{0.0f, 1.0f, 0.0f, 0.0f}; ///< +0x60: `.xyz` = unit L_ws (tests), `.w` = override fade_end
    float cur_jitter[2]{0.0f, 0.0f};                ///< +0x70: render-UV camera jitter
    float csm_inv_size{1.0f / 4096.0f};             ///< +0x78: 1 / csm_atlas_width
    u32 csm_dyn_mask{0u};                           ///< +0x7c: active CsmDynamicAtlas quadrant bits (0x0C)
};
static_assert(sizeof(RtShadowsMoonUbo) == 128u);
static_assert(offsetof(RtShadowsMoonUbo, width) == 0x40u);
static_assert(offsetof(RtShadowsMoonUbo, override_moon_dir) == 0x60u);
static_assert(offsetof(RtShadowsMoonUbo, csm_inv_size) == 0x78u);

/// 128-byte std140 UBO for `rt_shadows_local.comp`.
struct alignas(16) RtShadowsLocalUbo {
    float inv_view_row0[4]{1.0f, 0.0f, 0.0f, 0.0f}; ///< +0x00
    float inv_view_row1[4]{0.0f, 1.0f, 0.0f, 0.0f}; ///< +0x10
    float inv_view_row2[4]{0.0f, 0.0f, 1.0f, 0.0f}; ///< +0x20
    u32 width{0u};                                  ///< +0x30
    u32 height{0u};                                 ///< +0x34
    u32 frame_idx{0u};                              ///< +0x38
    u32 flags{0u}; ///< +0x3c: b0=bindless, b1=y_flip, b2=z_neg, b3=checkerboard, b4=no_trace, b5=cutout_opq
    u32 tiles_x{16u};                               ///< +0x40
    u32 tiles_y{9u};                                ///< +0x44
    u32 slices_z{24u};                              ///< +0x48
    u32 unsh_light_count{0u};                       ///< +0x4c
    u32 d0_dword_offset{0u};                        ///< +0x50: cbSceneParam offset in ssbo_1
    u32 spot_proj_count{0u};                        ///< +0x54
    u32 max_rays_per_pixel{1u};                     ///< +0x58: 1 (Medium RIS) or 2 (High Top1+RIS)
    float cur_jitter_x{0.0f};                       ///< +0x5c
    float z_near{0.1f};                             ///< +0x60
    float inv_log_far_over_near{0.0f};              ///< +0x64
    float max_dist{kRtShadowMoonFadeEndM};          ///< +0x68
    float cur_jitter_y{0.0f};                       ///< +0x6c
    float cur_proj[4]{1.0f, -1.0f, 1.0f, 0.0f};     ///< +0x70: SsrCameraSnapshot::proj
};
static_assert(sizeof(RtShadowsLocalUbo) == 128u);
static_assert(offsetof(RtShadowsLocalUbo, tiles_x) == 0x40u);
static_assert(offsetof(RtShadowsLocalUbo, z_near) == 0x60u);
static_assert(offsetof(RtShadowsLocalUbo, cur_proj) == 0x70u);

/// 176-byte std140 UBO for `rt_shadows_temporal.comp` & `rt_shadows_atrous.comp`.
struct alignas(16) RtShadowsDenoiseUbo {
    float cur_inv_view_row0[4]{1.0f, 0.0f, 0.0f, 0.0f}; ///< +0x00
    float cur_inv_view_row1[4]{0.0f, 1.0f, 0.0f, 0.0f}; ///< +0x10
    float cur_inv_view_row2[4]{0.0f, 0.0f, 1.0f, 0.0f}; ///< +0x20
    float cur_proj[4]{1.0f, -1.0f, 1.0f, 0.0f};         ///< +0x30: SsrCameraSnapshot::proj
    float prev_view_row0[4]{1.0f, 0.0f, 0.0f, 0.0f};    ///< +0x40
    float prev_view_row1[4]{0.0f, 1.0f, 0.0f, 0.0f};    ///< +0x50
    float prev_view_row2[4]{0.0f, 0.0f, 1.0f, 0.0f};    ///< +0x60
    float prev_proj[4]{1.0f, -1.0f, 1.0f, 0.0f};        ///< +0x70
    float cur_jitter[2]{0.0f, 0.0f};                    ///< +0x80
    float prev_jitter[2]{0.0f, 0.0f};                   ///< +0x88
    u32 width{0u};                                      ///< +0x90
    u32 height{0u};                                     ///< +0x94
    u32 mode{0u};        ///< +0x98: 0 = Moon, 1 = Local
    u32 flags{0u};       ///< +0x9c: b0=hist_valid, b1=y_flip, b2=write_gbuf, b3=checkerboard, b4=cb_parity
    u32 step_size{1u};   ///< +0xa0: A-Trous stride (1, 2, 3, 4)
    u32 pass_idx{0u};    ///< +0xa4: 0, 1, 2
    float max_history{20.0f}; ///< +0xa8
    float phi_normal{32.0f};  ///< +0xac
};
static_assert(sizeof(RtShadowsDenoiseUbo) == 176u);
static_assert(offsetof(RtShadowsDenoiseUbo, width) == 0x90u);
static_assert(offsetof(RtShadowsDenoiseUbo, step_size) == 0xa0u);

/// Thread-safe snapshot of live RT Shadows telemetry for F9 HUD, God Menu & `[AB-SNAPSHOT]`.
struct RtShadowsStatsSnapshot {
    bool hw_supported{false};
    bool active{false};
    u32 mode{0u}; // 0=Off, 1=Medium, 2=High
    u32 width{0u};
    u32 height{0u};
    u32 rt_local_lights_frame{0u};
    u32 cubemaps_bypassed_frame{0u};
    float ms_moon_prebar{0.0f};
    float ms_moon_trace{0.0f};
    float ms_moon_temporal{0.0f};
    float ms_moon_at0{0.0f};
    float ms_moon_at1{0.0f};
    float ms_moon_at2{0.0f};
    float ms_moon_denoise{0.0f};
    float ms_moon_total{0.0f};
    float ms_local_prebar{0.0f};
    float ms_local_trace{0.0f};
    float ms_local_temporal{0.0f};
    float ms_local_at0{0.0f};
    float ms_local_at1{0.0f};
    float ms_local_at2{0.0f};
    float ms_local_denoise{0.0f};
    float ms_local_total{0.0f};
    u64 vram_bytes{0u};

    [[nodiscard]] float MoonAtrousMs() const noexcept {
        return ms_moon_at0 + ms_moon_at1 + ms_moon_at2;
    }
    [[nodiscard]] float LocalAtrousMs() const noexcept {
        return ms_local_at0 + ms_local_at1 + ms_local_at2;
    }
    [[nodiscard]] float TotalMs() const noexcept {
        const float span = ms_moon_total + ms_local_total;
        return (span > 0.0f) ? span
                             : (ms_moon_trace + ms_moon_denoise + ms_local_trace + ms_local_denoise);
    }
};

} // namespace Vulkan

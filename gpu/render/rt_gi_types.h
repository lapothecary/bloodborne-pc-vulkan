// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Pure-CPU Contract for Hardware RTAO + Art-Direction-Preserving
// Hardware RT-GI (`VK_KHR_ray_query`).
//
// Zero Vulkan header dependencies — shared by:
//   - `gpu/render/vk_rt_gi.{h,cpp}` (`VkRtGiPass`: Half-Res Cosine-Hemisphere RT-GI + World-Space
//     RTAO + 100% 16-bit FP16 Temporal SVGF + 3-Pass Variance-Guided A-Trous + Full-Res Bilateral
//     Multiplicative-RTAO + Additive-GI Composite)
//   - `gpu/render/shaders/rt_gi_{rad_spd,trace,temporal,atrous}.comp` &
//     `rt_gi_{composite,debug_blit}.frag` (exact std140 / push-constant ABI, strictly 0 OpImageFetch)
//   - `gpu/shim/bbport_settings.h`, `bb_overlay_settings.cpp`, `bb_overlay_telemetry_hud.cpp`
//   - `tests/test_rt_gi.cpp` (pure-CPU contract + live Vulkan VVL tests)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "common/types.h"

namespace Vulkan {

/// Player-facing Hardware RT-GI & RTAO preset (0 = Off -> strictly 0.00 ms & 0 B VRAM).
enum class RtGiMode : u8 {
    Off = 0u,
    Low = 1u,    ///< Quarter-rate 2x2 Bayer Half-Res RT-GI (0.25x, fast opaque, 28 m reach)
    Medium = 2u, ///< Half-Res 2x1 Checkerboard RT-GI (0.50x, 40 m reach)
    High = 3u,   ///< Full Half-Res RT-GI (1.00x, 48 m reach, 96 LDS lights)
};

/// Standardized Developer Debug visualization modes (`Insert -> Developer Debug -> RT-GI Debug View`).
/// Strictly uniform across all 4 RT modules: `0 = Off`, `1 = Final (No DoF)`, `2 = Split`, `3+ = X-Ray`.
enum class RtGiDebugMode : u8 {
    Off = 0u,          ///< Normal game rendering
    Final = 1u,        ///< Crisp final composite (skips DoF for distant inspection)
    Split = 2u,        ///< Split screen: Left = Direct Only | Right = +RT-GI (2px divider)
    GiIrradiance = 3u, ///< Isolated denoised 360-deg diffuse RT-GI irradiance
    HitSourceMask = 4u,///< GI Hit Source Mask (Green=Screen HDR, Blue=Off-Screen 360, Yellow=Sky)
};

/// Standardized Developer Debug visualization modes (`Insert -> Developer Debug -> RTAO Debug View`).
enum class RtaoDebugMode : u8 {
    Off = 0u,      ///< Normal game rendering
    Final = 1u,    ///< Crisp final composite (skips DoF)
    Split = 2u,    ///< Split screen: Left = AO Off | Right = Hardware RTAO (2px divider)
    RtaoOnly = 3u, ///< Isolated denoised 3D Hardware RTAO
};

/// Bit flags for `RtRtaoTraceUbo::params[0]`.
inline constexpr u32 kRtRtaoTraceFlagSaveGiHit = 1u << 0u;        ///< Save 64-bit RG32Uint hit for fused RT-GI
inline constexpr u32 kRtRtaoTraceFlagGiFullHalfRes = 1u << 1u;    ///< RT-GI High: save every half-res px
inline constexpr u32 kRtRtaoTraceFlagHasBindless = 1u << 2u;      ///< Bindless Set 2 valid
inline constexpr u32 kRtRtaoTraceFlagSkipRayQuery = 1u << 3u;     ///< `BB_RT_GI_TRACE=0` bisection
inline constexpr u32 kRtRtaoTraceFlagGiQuarterHalfRes = 1u << 4u; ///< RT-GI Low: save 2x2 Bayer quarter of half-res

/// Bit flags for `RtGiTraceUbo::params0[0]`.
inline constexpr u32 kRtGiTraceFlagFullHalfRes = 1u << 0u;      ///< High: trace/shade every half-res pixel
inline constexpr u32 kRtGiTraceFlagHasBindless = 1u << 1u;      ///< Bindless Set 2 valid
inline constexpr u32 kRtGiTraceFlagHasDirLight = 1u << 2u;      ///< Live ps_d92266b9 Moon/Fill CB
inline constexpr u32 kRtGiTraceFlagHasFogCb = 1u << 3u;         ///< Live ps_32e47788 GPARAM sky/fog CB
inline constexpr u32 kRtGiTraceFlagHasClusterLights = 1u << 4u; ///< Live VkClusteredLightPass lights
inline constexpr u32 kRtGiTraceFlagSkipRayQuery = 1u << 5u;     ///< `BB_RT_GI_TRACE=0` bisection
inline constexpr u32 kRtGiTraceFlagMoonShadowRay = 1u << 6u;    ///< Short 36 m opaque Moon shadow ray on P_hit
inline constexpr u32 kRtGiTraceFlagUseCachedGiHit = 1u << 7u;   ///< Fused RTAO+RT-GI: consume RG32Uint hit cache (0 primary rays!)
inline constexpr u32 kRtGiTraceFlagQuarterHalfRes = 1u << 8u;   ///< Low: 2x2 Bayer quarter of half-res (0.25x)
inline constexpr u32 kRtGiTraceFlagCutoutOpaque = 1u << 9u;     ///< Low: fast opaque ray flag (0 any-hit round-trips)

/// Bit flags for `RtGiDenoiseUbo::ctrl[0]`.
inline constexpr u32 kRtGiDenoiseFlagHistValid = 1u << 0u;
inline constexpr u32 kRtGiDenoiseFlagFullHalfRes = 1u << 1u;
inline constexpr u32 kRtGiDenoiseFlagSkipAtrous = 1u << 2u;      ///< `BB_RT_GI_ATROUS=0` bisection
inline constexpr u32 kRtGiDenoiseFlagQuarterHalfRes = 1u << 3u;  ///< Low: 2x2 Bayer quarter-half-res reconstruction
inline constexpr u32 kRtGiDenoiseFlagHasObjMotion = 1u << 4u;    ///< Per-vertex Character ObjectMotion (`RG32UI`) bound

/// Bit flags for `RtGiCompPush::flags`.
inline constexpr u32 kRtGiCompFlagSplitRight = 1u << 2u; ///< Split debug: discard Left half (`uv.x < 0.5`)

/// Hard VRAM cap target for Stage 3C+3D combined (Full-Res RTAO + Half-Res RT-GI + fused hit cache)
/// at 2560x1440 (`<= 104 MiB`; standalone Full-Res RTAO `~49.2 MiB`, standalone RT-GI `~44.3 MiB`).
inline constexpr u64 kRtGiVramBudget1440pBytes = 104ull * 1024ull * 1024ull;

/// Default RTAO world-space occlusion radius in meters (tight Gothic hood/collar/crevice contact;
/// `1.25 m` cuts BVH traversal ~25% vs `1.8 m` while delivering cleaner local contact occlusion).
inline constexpr float kRtGiDefaultAoRadiusM = 1.25f;
/// Default GI bounce ray max reach in meters (covers full Oedon Chapel, Clocktower & Yharnam plazas).
inline constexpr float kRtGiDefaultMaxDistHighM = 48.0f;
inline constexpr float kRtGiDefaultMaxDistMedM = 40.0f;
inline constexpr float kRtGiDefaultMaxDistLowM = 28.0f;

/// Parses `BB_RT_GI` env var:
///   - unset / empty / invalid -> `-1` (use UI/INI setting)
///   - `0` / `off` / `false`   -> `0` (kill-switch: force Off)
///   - `1` / `low`             -> `1` (Low, 0.25x)
///   - `2` / `med` / `medium`  -> `2` (Medium, 0.50x)
///   - `3` / `high` / `full`   -> `3` (High, 1.00x)
[[nodiscard]] inline int ParseRtGiEnvOverride(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0 || std::strcmp(raw, "false") == 0) {
        return 0;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "low") == 0 ||
        std::strcmp(raw, "LOW") == 0) {
        return 1;
    }
    if (std::strcmp(raw, "2") == 0 || std::strcmp(raw, "med") == 0 ||
        std::strcmp(raw, "medium") == 0 || std::strcmp(raw, "MEDIUM") == 0) {
        return 2;
    }
    if (std::strcmp(raw, "3") == 0 || std::strcmp(raw, "high") == 0 ||
        std::strcmp(raw, "HIGH") == 0 || std::strcmp(raw, "full") == 0) {
        return 3;
    }
    char* end = nullptr;
    const long v = std::strtol(raw, &end, 10);
    if (end == raw) {
        return -1;
    }
    if (v <= 0) {
        return 0;
    }
    return (v >= 3) ? 3 : static_cast<int>(v);
}

/// Diagnostic runtime environment toggles for Stage 3C+3D profiling & bisection.
struct RtGiDiagEnv {
    bool trace_enabled{true};
    bool temporal_enabled{true};
    bool atrous_enabled{true};
    bool ao_darken_enabled{true};
    bool pipeline_stats{false};
};

[[nodiscard]] inline RtGiDiagEnv ParseRtGiDiagEnvFromStrings(const char* trace_s,
                                                             const char* temporal_s,
                                                             const char* atrous_s,
                                                             const char* ao_darken_s,
                                                             const char* pipe_stats_s) noexcept {
    auto parse_bool_default_true = [](const char* s) noexcept -> bool {
        if (!s || s[0] == '\0') {
            return true;
        }
        return !(std::strcmp(s, "0") == 0 || std::strcmp(s, "off") == 0 ||
                 std::strcmp(s, "false") == 0);
    };
    auto parse_bool_default_false = [](const char* s) noexcept -> bool {
        if (!s || s[0] == '\0') {
            return false;
        }
        return std::strcmp(s, "1") == 0 || std::strcmp(s, "on") == 0 ||
               std::strcmp(s, "true") == 0;
    };
    RtGiDiagEnv env{};
    env.trace_enabled = parse_bool_default_true(trace_s);
    env.temporal_enabled = parse_bool_default_true(temporal_s);
    env.atrous_enabled = parse_bool_default_true(atrous_s);
    env.ao_darken_enabled = parse_bool_default_true(ao_darken_s);
    env.pipeline_stats = parse_bool_default_false(pipe_stats_s);
    return env;
}

/// Clamps player-facing RT-GI bounce intensity (`0.20..2.00`, `1.00 = 100%` Faithful default).
[[nodiscard]] constexpr float ClampRtGiIntensity(float raw) noexcept {
    if (!(raw >= 0.20f)) {
        return 0.20f;
    }
    if (raw > 2.00f) {
        return 2.00f;
    }
    return raw;
}

/// Packs `(linear_z, oct_normal, hist_len)` into `R32Uint` (`z15 | ox6 | oy6 | len5`).
/// Matches `rt_gi_{rad_spd,temporal,atrous}.comp` bit-for-bit.
[[nodiscard]] inline u32 PackRtGiGbufLen(float linear_z, float oct_x, float oct_y,
                                         u32 hist_len) noexcept {
    if (!(linear_z > 0.01f)) {
        return 0u;
    }
    const float clamped = std::clamp(linear_z, 0.05f, 512.0f);
    const float norm = std::clamp(std::log2(clamped * 20.0f) * (1.0f / 13.3219280949f), 0.0f, 1.0f);
    const u32 z15 = std::clamp(1u + static_cast<u32>(norm * 32766.0f + 0.5f), 1u, 32767u);
    const u32 ox = std::clamp(
        static_cast<u32>((std::clamp(oct_x, -1.0f, 1.0f) * 0.5f + 0.5f) * 63.0f + 0.5f), 0u, 63u);
    const u32 oy = std::clamp(
        static_cast<u32>((std::clamp(oct_y, -1.0f, 1.0f) * 0.5f + 0.5f) * 63.0f + 0.5f), 0u, 63u);
    const u32 l5 = std::min(hist_len, 31u);
    return z15 | (ox << 15u) | (oy << 21u) | (l5 << 27u);
}

[[nodiscard]] inline bool UnpackRtGiGbufLen(u32 packed, float& out_z, float& out_oct_x,
                                            float& out_oct_y, u32& out_len) noexcept {
    const u32 z15 = packed & 0x7FFFu;
    if (z15 == 0u) {
        out_z = 0.0f;
        out_oct_x = 0.0f;
        out_oct_y = 0.0f;
        out_len = 0u;
        return false;
    }
    const float t = static_cast<float>(z15 - 1u) * (1.0f / 32766.0f);
    out_z = 0.05f * std::exp2(t * 13.3219280949f);
    out_oct_x = static_cast<float>((packed >> 15u) & 63u) * (2.0f / 63.0f) - 1.0f;
    out_oct_y = static_cast<float>((packed >> 21u) & 63u) * (2.0f / 63.0f) - 1.0f;
    out_len = (packed >> 27u) & 31u;
    return true;
}

/// Packs full-res RTAO G-Buffer `(linear_z, oct_normal)` into `R32Uint` (`z16 | ox8 | oy8`).
/// Matches `rt_rtao_{trace,temporal,atrous}.comp` bit-for-bit.
[[nodiscard]] inline u32 PackRtaoGbufZ16Oct16(float linear_z, float oct_x, float oct_y) noexcept {
    if (!(linear_z > 0.01f)) {
        return 0u;
    }
    const float clamped = std::clamp(linear_z, 0.05f, 512.0f);
    const float norm = std::clamp(std::log2(clamped * 20.0f) * (1.0f / 13.3219280949f), 0.0f, 1.0f);
    const u32 z16 = std::clamp(1u + static_cast<u32>(norm * 65534.0f + 0.5f), 1u, 65535u);
    const u32 ox = std::clamp(
        static_cast<u32>((std::clamp(oct_x, -1.0f, 1.0f) * 0.5f + 0.5f) * 255.0f + 0.5f), 0u, 255u);
    const u32 oy = std::clamp(
        static_cast<u32>((std::clamp(oct_y, -1.0f, 1.0f) * 0.5f + 0.5f) * 255.0f + 0.5f), 0u, 255u);
    return z16 | (ox << 16u) | (oy << 24u);
}

[[nodiscard]] inline bool UnpackRtaoGbufZ16Oct16(u32 packed, float& out_z, float& out_oct_x,
                                                 float& out_oct_y) noexcept {
    const u32 z16 = packed & 0xFFFFu;
    if (z16 == 0u) {
        out_z = 0.0f;
        out_oct_x = 0.0f;
        out_oct_y = 0.0f;
        return false;
    }
    const float t = static_cast<float>(z16 - 1u) * (1.0f / 65534.0f);
    out_z = 0.05f * std::exp2(t * 13.3219280949f);
    out_oct_x = static_cast<float>((packed >> 16u) & 255u) * (2.0f / 255.0f) - 1.0f;
    out_oct_y = static_cast<float>((packed >> 24u) & 255u) * (2.0f / 255.0f) - 1.0f;
    return true;
}

/// Packs full-res RTAO temporal history `(ao_11bit, len_5bit)` into `R16Uint` (8x finer than R8Unorm, up to 31 frames!).
[[nodiscard]] inline u32 PackRtaoHist11Len5(float ao, u32 len) noexcept {
    const u32 a11 = std::clamp(static_cast<u32>(std::clamp(ao, 0.0f, 1.0f) * 2047.0f + 0.5f), 0u,
                               2047u);
    const u32 l5 = std::min(len, 31u);
    return a11 | (l5 << 11u);
}

inline void UnpackRtaoHist11Len5(u32 packed, float& out_ao, u32& out_len) noexcept {
    out_ao = static_cast<float>(packed & 0x7FFu) * (1.0f / 2047.0f);
    out_len = (packed >> 11u) & 31u;
}

/// Computes exact image VRAM footprint for `VkRtGiPass` at full scene resolution `(w, h)`:
///   - Full-Res Checkerboard RTAO targets (`rtao_gbuf_[0,1]` R32Uint x 2 + `rtao_hist_[0,1]`
///     R16Uint [12-bit AO + 4-bit len] x 2 + `rtao_raw_` R8Unorm + `rtao_ping_` R8Unorm = 49.22 MiB)
///   - Half-Res RT-GI targets (`gi_gbuf_raw_` + `gi_gbuf_[0,1]` R32Uint x 3 + `rad_pyramid_` 4 mips
///     + `gi_raw_` + `gi_hist_[0,1]` RGBA16F + `gi_moments_[0,1]` RG16F + `gi_ping_` + `gi_src_mask_` = 44.30 MiB)
///   - Fused GI hit cache (`gi_hit_cache_` RG32Uint = 7.03 MiB, allocated lazily ONLY when both on)
/// Total at 2560x1440: `~100.55 MiB <= 104 MiB` (standalone RTAO `~49.2 MiB`, standalone GI `~44.3 MiB`).
[[nodiscard]] constexpr u64 EstimateRtGiVramBytes(u32 width, u32 height,
                                                  bool include_rtao = true,
                                                  bool include_gi = true) noexcept {
    if (width == 0u || height == 0u || (!include_rtao && !include_gi)) {
        return 0u;
    }
    const u64 full_px = static_cast<u64>(width) * static_cast<u64>(height);
    const u32 half_w = (width + 1u) >> 1u;
    const u32 half_h = (height + 1u) >> 1u;
    const u64 half_px = static_cast<u64>(half_w) * static_cast<u64>(half_h);
    u64 total = 0u;
    if (include_rtao) {
        total += full_px * 4ull * 2u; // rtao_gbuf_[0,1] (Full-Res R32Uint x 2: z16 | ox8 | oy8)
        total += full_px * 2ull * 2u; // rtao_hist_[0,1] (Full-Res R16Uint x 2: 12-bit AO | 4-bit len)
        total += full_px * 1ull;      // rtao_raw_ (Full-Res R8Unorm)
        total += full_px * 1ull;      // rtao_ping_ (Full-Res R8Unorm)
    }
    if (include_gi) {
        total += half_px * 4ull * 3u; // gi_gbuf_raw_ + gi_gbuf_[0,1] (Half-Res R32Uint x 3)
        u64 pyr_px = 0u;
        u32 mw = half_w;
        u32 mh = half_h;
        for (u32 m = 0u; m < 4u; ++m) {
            pyr_px += static_cast<u64>(mw) * static_cast<u64>(mh);
            mw = (mw > 1u) ? (mw >> 1u) : 1u;
            mh = (mh > 1u) ? (mh >> 1u) : 1u;
        }
        total += pyr_px * 4ull;        // rad_pyramid_ (B10G11R11F 4 mips)
        total += half_px * 4ull;       // gi_raw_ (B10G11R11F)
        total += half_px * 8ull * 2u;  // gi_hist_[0,1] (RGBA16F x 2, 100% 16-bit FP16 history!)
        total += half_px * 4ull * 2u;  // gi_moments_[0,1] (RG16F x 2)
        total += half_px * 4ull;       // gi_ping_ (B10G11R11F)
        total += half_px * 1ull;       // gi_src_mask_ (R8Uint, GI Hit Source Mask debug view)
    }
    if (include_rtao && include_gi) {
        total += half_px * 8ull; // gi_hit_cache_ (RG32Uint fused hit packet, 0 B when standalone!)
    }
    return total;
}

// Hard Stage 3C+3D architectural invariant: Full-Res RTAO + Half-Res RT-GI <= 104 MiB @ 1440p!
static_assert(EstimateRtGiVramBytes(2560u, 1440u, true, true) <= kRtGiVramBudget1440pBytes);
static_assert(EstimateRtGiVramBytes(2560u, 1440u, true, false) <= 52ull * 1024ull * 1024ull);
static_assert(EstimateRtGiVramBytes(2560u, 1440u, false, true) <= 48ull * 1024ull * 1024ull);

/// 160-byte std140 UBO for `rt_rtao_trace.comp`.
struct alignas(16) RtRtaoTraceUbo {
    float cur_inv_view_row0[4]{};   ///< +0x00 View -> World row 0 (.w = cam_x)
    float cur_inv_view_row1[4]{};   ///< +0x10 View -> World row 1 (.w = cam_y)
    float cur_inv_view_row2[4]{};   ///< +0x20 View -> World row 2 (.w = cam_z)
    float cur_proj[4]{};            ///< +0x30 (proj_00, proj_11 [+Y down], proj_22, proj_23)
    float cur_jitter_inv_half[4]{}; ///< +0x40 (jitter_u, jitter_v, 1/half_w, 1/half_h)
    float inv_full_ranges[4]{};     ///< +0x50 (1/full_w, 1/full_h, ao_radius_m, gi_max_dist_m)
    u32 dims[4]{};                  ///< +0x60 (half_w, half_h, full_w, full_h)
    u32 params[4]{};                ///< +0x70 (flags, frame_idx, gi_parity, pad)
    float tunings[4]{};             ///< +0x80 (near_bias_m, dist_bias_slope, grazing_boost, pad)
    float reserved[4]{};            ///< +0x90 reserved
};
static_assert(sizeof(RtRtaoTraceUbo) == 160u);
static_assert(alignof(RtRtaoTraceUbo) == 16u);

/// 16-byte push constant for Full-Res `rt_rtao_atrous.comp` (Pass 1 writes native R8Unorm [r13+0xc0] directly).
struct alignas(16) RtRtaoAtrousPush {
    s32 step_size{1};
    u32 pass_idx{0u};
    u32 flags{0u};        ///< bit 0 = write_native_ao, bit 1 = split_right (Left = 1.0 Off | Right = RTAO)
    float ao_power{1.15f};
};
static_assert(sizeof(RtRtaoAtrousPush) == 16u);

/// 16-byte GPU ray counter struct for `rt_rtao_trace.comp`.
struct alignas(16) RtRtaoGpuCounters {
    u32 rtao_rays{0u};
    u32 rtao_occluded{0u};
    u32 gi_hits_saved{0u};
    u32 gi_skies_saved{0u};
};
static_assert(sizeof(RtRtaoGpuCounters) == 16u);

/// 224-byte std140 UBO for `rt_gi_trace.comp`.
struct alignas(16) RtGiTraceUbo {
    float cur_inv_view_row0[4]{};   ///< +0x00 View -> World row 0 (.w = cam_x)
    float cur_inv_view_row1[4]{};   ///< +0x10 View -> World row 1 (.w = cam_y)
    float cur_inv_view_row2[4]{};   ///< +0x20 View -> World row 2 (.w = cam_z)
    float cur_view_row0[4]{};       ///< +0x30 World -> View row 0
    float cur_view_row1[4]{};       ///< +0x40 World -> View row 1
    float cur_view_row2[4]{};       ///< +0x50 World -> View row 2
    float cur_proj[4]{};            ///< +0x60 (proj_00, proj_11 [+Y down], proj_22, proj_23)
    float cur_jitter_inv_half[4]{}; ///< +0x70 (jitter_u, jitter_v, 1/half_w, 1/half_h)
    u32 dims[4]{};                  ///< +0x80 (half_w, half_h, full_w, full_h)
    u32 params0[4]{};               ///< +0x90 (flags, frame_idx, light_count, dir_d0_dword_offset)
    u32 params1[4]{};               ///< +0xA0 (fog_d0_dword_offset, rad_max_mip, max_local_lights, parity)
    float tunings[4]{};             ///< +0xB0 (ao_radius_m, max_ray_dist_m, sky_scale, firefly_clamp)
    float prev_inv_dims[4]{};       ///< +0xC0 (1/full_w, 1/full_h, bounce_scale, pad)
    float reserved[4]{};            ///< +0xD0 reserved for future multi-bounce / SER tuning
};
static_assert(sizeof(RtGiTraceUbo) == 224u);
static_assert(alignof(RtGiTraceUbo) == 16u);
static_assert(offsetof(RtGiTraceUbo, cur_proj) == 96u);
static_assert(offsetof(RtGiTraceUbo, dims) == 128u);
static_assert(offsetof(RtGiTraceUbo, tunings) == 176u);

/// 160-byte std140 UBO shared by `rt_gi_temporal.comp` and `rt_gi_atrous.comp`.
struct alignas(16) RtGiDenoiseUbo {
    float reproject_row0[4]{}; ///< +0x00 `prev_view * cur_inv_view` row 0
    float reproject_row1[4]{}; ///< +0x10 `prev_view * cur_inv_view` row 1
    float reproject_row2[4]{}; ///< +0x20 `prev_view * cur_inv_view` row 2
    float cur_proj[4]{};       ///< +0x30 (proj_00, proj_11 [+Y down], proj_22, proj_23)
    float prev_proj[4]{};      ///< +0x40 previous frame projection
    float jitter_params[4]{};  ///< +0x50 (cur_ju, cur_jv, prev_ju, prev_jv)
    u32 dims[4]{};             ///< +0x60 (half_w, half_h, full_w, full_h)
    u32 ctrl[4]{};             ///< +0x70 (flags, parity, cam_speed_bits, max_history_bits)
    float atrous[4]{};         ///< +0x80 (phi_luma, phi_normal, phi_depth, phi_ao)
    float inv_dims[4]{};       ///< +0x90 (1/half_w, 1/half_h, 1/full_w, 1/full_h)
};
static_assert(sizeof(RtGiDenoiseUbo) == 160u);
static_assert(alignof(RtGiDenoiseUbo) == 16u);
static_assert(offsetof(RtGiDenoiseUbo, cur_proj) == 48u);
static_assert(offsetof(RtGiDenoiseUbo, dims) == 96u);
static_assert(offsetof(RtGiDenoiseUbo, atrous) == 128u);

/// 32-byte push constant for `rt_gi_rad_spd.comp`.
struct alignas(16) RtGiPrePush {
    u32 half_w{0u};
    u32 half_h{0u};
    float proj_z{0.0f};
    float proj_w{0.0f};
    float firefly_clamp{14.0f};
    u32 pad0{0u};
    u32 pad1{0u};
    u32 pad2{0u};
};
static_assert(sizeof(RtGiPrePush) == 32u);

/// 16-byte push constant for `rt_gi_atrous.comp`.
struct alignas(16) RtGiAtrousPush {
    int step_size{1};
    u32 pass_idx{0u};
    u32 pad0{0u};
    u32 pad1{0u};
};
static_assert(sizeof(RtGiAtrousPush) == 16u);

/// 32-byte push constant for `rt_gi_composite.frag`.
struct alignas(16) RtGiCompPush {
    float inv_half_w{0.0f};
    float inv_half_h{0.0f};
    float proj_z{0.0f};
    float proj_w{0.0f};
    float intensity{1.0f};
    float ao_strength{0.58f};
    u32 flags{0u};
    float max_dist{72.0f};
};
static_assert(sizeof(RtGiCompPush) == 32u);

/// 32-byte push constant for `rt_gi_debug_blit.frag`.
struct alignas(16) RtGiDebugPush {
    u32 debug_mode{0u}; ///< 3 = GI Irradiance, 4 = GI Hit Source Mask, 5 = Hardware RTAO Only
    float intensity{1.0f};
    float inv_half_w{0.0f};
    float inv_half_h{0.0f};
    float proj_z{0.0f};
    float proj_w{0.0f};
    u32 pad0{0u};
    u32 pad1{0u};
};
static_assert(sizeof(RtGiDebugPush) == 32u);

/// 32-byte GPU ray counter struct read back asynchronously per ring slot.
struct alignas(16) RtGiGpuCounters {
    u32 traced_rays{0u};
    u32 screen_hits{0u};
    u32 offscreen_hits{0u};
    u32 sky_misses{0u};
    u32 ao_occluded{0u};
    u32 pad0{0u};
    u32 pad1{0u};
    u32 pad2{0u};
};
static_assert(sizeof(RtGiGpuCounters) == 32u);

/// Thread-safe telemetry snapshot surfaced in F9 HUD, God Menu & `[AB-SNAPSHOT]`.
struct RtGiStatsSnapshot {
    bool active{false};
    bool rtao_active{false};
    bool rtao_fused{false}; ///< True when RTAO + RT-GI shared the same BVH ray pass!
    bool hw_supported{false};
    u8 mode{0u};            ///< RtGiMode (0=Off, 1=Medium, 2=High)
    u8 debug_mode{0u};      ///< RtGiDebugMode
    u8 rtao_debug_mode{0u}; ///< RtaoDebugMode
    u32 width{0u};
    u32 height{0u};
    // RTAO sub-pass timings (ms)
    float rtao_trace_ms{0.0f};
    float rtao_denoise_ms{0.0f};
    float rtao_upsample_ms{0.0f};
    float rtao_total_ms{0.0f};
    u32 rtao_rays{0u};
    // RT-GI sub-pass timings (ms)
    float pre_ms{0.0f};
    float trace_ms{0.0f};
    float temporal_ms{0.0f};
    float atrous_ms{0.0f};
    float composite_ms{0.0f};
    float total_ms{0.0f};
    float cpu_ms{0.0f};
    u32 traced_rays{0u};
    u32 screen_hits{0u};
    u32 offscreen_hits{0u};
    u32 sky_misses{0u};
    float ao_occluded_pct{0.0f};
    u64 vram_bytes{0u};
};

} // namespace Vulkan

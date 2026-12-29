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
    Medium = 1u, ///< Half-Res 2x1 Checkerboard RT-GI + World-Space RTAO (1 cosine ray/traced px)
    High = 2u,   ///< Full Half-Res RT-GI + 2-spp World-Space RTAO + Off-Screen Moon Shadow Ray
};

/// Developer Debug visualization modes (`Insert -> Developer Debug -> RT GI & AO Debug View`).
enum class RtGiDebugMode : u8 {
    Off = 0u,          ///< Normal game rendering
    Final = 1u,        ///< Crisp final composite (skips DoF for distant inspection)
    GiIrradiance = 2u, ///< Isolated denoised 360-deg diffuse RT-GI irradiance
    RtaoOnly = 3u,     ///< Isolated world-space 3D Hardware RTAO (0 screen-edge fade)
    SplitAoAndGi = 4u, ///< Split screen: Left = Hardware RTAO | Right = RT-GI Irradiance
};

/// Bit flags for `RtGiTraceUbo::params0[0]`.
inline constexpr u32 kRtGiTraceFlagFullHalfRes = 1u << 0u;     ///< High: trace every half-res pixel
inline constexpr u32 kRtGiTraceFlagHasBindless = 1u << 1u;     ///< Bindless Set 2 valid
inline constexpr u32 kRtGiTraceFlagHasDirLight = 1u << 2u;     ///< Live ps_d92266b9 Moon/Fill CB
inline constexpr u32 kRtGiTraceFlagHasFogCb = 1u << 3u;        ///< Live ps_32e47788 GPARAM sky/fog CB
inline constexpr u32 kRtGiTraceFlagHasClusterLights = 1u << 4u;///< Live VkClusteredLightPass lights
inline constexpr u32 kRtGiTraceFlagSkipRayQuery = 1u << 5u;    ///< `BB_RT_GI_TRACE=0` bisection
inline constexpr u32 kRtGiTraceFlagMoonShadowRay = 1u << 6u;   ///< High: 1-tap opaque Moon shadow ray on P_hit
inline constexpr u32 kRtGiTraceFlagExtraAoRay = 1u << 7u;      ///< High: 2nd complementary short RTAO ray

/// Bit flags for `RtGiDenoiseUbo::ctrl[0]`.
inline constexpr u32 kRtGiDenoiseFlagHistValid = 1u << 0u;
inline constexpr u32 kRtGiDenoiseFlagFullHalfRes = 1u << 1u;
inline constexpr u32 kRtGiDenoiseFlagSkipAtrous = 1u << 2u;    ///< `BB_RT_GI_ATROUS=0` bisection

/// Bit flags for `RtGiCompPush::flags`.
inline constexpr u32 kRtGiCompFlagAoDarken = 1u << 0u;         ///< Enable RTAO crevice darkening
inline constexpr u32 kRtGiCompFlagHeroReadability = 1u << 1u;  ///< Protect dark near-camera Hunter silhouette

/// Hard VRAM cap target for Stage 3C+3D at 2560x1440 (`<= 64 MiB`, half-res 16-bit FP16 history).
inline constexpr u64 kRtGiVramBudget1440pBytes = 64ull * 1024ull * 1024ull;

/// Default RTAO world-space occlusion radius in meters (tight Gothic crevices & architecture).
inline constexpr float kRtGiDefaultAoRadiusM = 2.4f;
/// Default GI bounce ray max reach in meters (covers full Oedon Chapel, Clocktower & Yharnam plazas).
inline constexpr float kRtGiDefaultMaxDistHighM = 22.0f;
inline constexpr float kRtGiDefaultMaxDistMedM = 18.0f;

/// Parses `BB_RT_GI` env var:
///   - unset / empty / invalid -> `-1` (use UI/INI setting)
///   - `0` / `off` / `false`   -> `0` (kill-switch: force Off)
///   - `1` / `med` / `medium`  -> `1` (Medium)
///   - `2` / `high` / `full`   -> `2` (High)
[[nodiscard]] inline int ParseRtGiEnvOverride(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0 || std::strcmp(raw, "false") == 0) {
        return 0;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "med") == 0 ||
        std::strcmp(raw, "medium") == 0 || std::strcmp(raw, "MEDIUM") == 0) {
        return 1;
    }
    if (std::strcmp(raw, "2") == 0 || std::strcmp(raw, "high") == 0 ||
        std::strcmp(raw, "HIGH") == 0 || std::strcmp(raw, "full") == 0) {
        return 2;
    }
    char* end = nullptr;
    const long v = std::strtol(raw, &end, 10);
    if (end == raw) {
        return -1;
    }
    if (v <= 0) {
        return 0;
    }
    return (v >= 2) ? 2 : 1;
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

/// Computes exact image VRAM footprint for `VkRtGiPass` at full scene resolution `(w, h)`:
///   - `rad_pyramid_` (`B10G11R11F`, half-res 4 mips)
///   - `gi_raw_` (`RGBA16F`, half-res — `.rgb` = raw GI, `.a` = raw RTAO)
///   - `gi_hist_[0,1]` (`RGBA16F` x 2, half-res — 100% 16-bit FP16 history!)
///   - `gi_moments_[0,1]` (`RG16F` x 2, half-res — luminance moments for SVGF variance)
///   - `gi_gbuf_[0,1]` (`R32Uint` x 2, half-res — packed `z15 | oct_n12 | hist_len5`)
///   - `gi_ping_` (`RGBA16F`, half-res — ping-pong buffer for 3-pass A-Trous)
[[nodiscard]] constexpr u64 EstimateRtGiVramBytes(u32 width, u32 height) noexcept {
    if (width == 0u || height == 0u) {
        return 0u;
    }
    const u32 half_w = (width + 1u) >> 1u;
    const u32 half_h = (height + 1u) >> 1u;
    const u64 half_px = static_cast<u64>(half_w) * static_cast<u64>(half_h);
    u64 pyr_px = 0u;
    u32 mw = half_w;
    u32 mh = half_h;
    for (u32 m = 0u; m < 4u; ++m) {
        pyr_px += static_cast<u64>(mw) * static_cast<u64>(mh);
        mw = (mw > 1u) ? (mw >> 1u) : 1u;
        mh = (mh > 1u) ? (mh >> 1u) : 1u;
    }
    const u64 rad_bytes = pyr_px * 4ull;        // B10G11R11F 4 mips
    const u64 raw_bytes = half_px * 8ull;       // RGBA16F (raw trace + A-Trous pass 1 ping-pong)
    const u64 hist_bytes = half_px * 8ull * 2u; // RGBA16F x 2 (100% 16-bit FP16 history)
    const u64 mom_bytes = half_px * 4ull * 2u;  // RG16F x 2
    const u64 gbuf_raw_bytes = half_px * 4ull;  // R32Uint (current-frame raw z15 | oct12)
    const u64 gbuf_bytes = half_px * 4ull * 2u; // R32Uint x 2 (temporal z15 | oct12 | len5)
    const u64 ping_bytes = half_px * 8ull;      // RGBA16F (A-Trous pass 0/2 + final denoised output)
    return rad_bytes + raw_bytes + hist_bytes + mom_bytes + gbuf_raw_bytes + gbuf_bytes +
           ping_bytes;
}

// Hard Stage 3C+3D architectural invariant: 1440p VRAM strictly <= 64 MiB (~46.9 MiB actual)!
static_assert(EstimateRtGiVramBytes(2560u, 1440u) <= kRtGiVramBudget1440pBytes);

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

/// 16-byte push constant for `rt_gi_debug_blit.frag`.
struct alignas(16) RtGiDebugPush {
    u32 debug_mode{0u}; ///< 2 = GI Irradiance, 3 = RTAO Only, 4 = Split Left AO / Right GI
    float intensity{1.0f};
    float pad0{0.0f};
    float pad1{0.0f};
};
static_assert(sizeof(RtGiDebugPush) == 16u);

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
    bool hw_supported{false};
    u8 mode{0u};       ///< RtGiMode
    u8 debug_mode{0u}; ///< RtGiDebugMode
    u32 width{0u};
    u32 height{0u};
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

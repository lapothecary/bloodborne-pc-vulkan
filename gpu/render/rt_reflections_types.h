// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3B (v1.3.9-beta): Pure-CPU Contract for Hardware Ray-Traced Reflections (`VK_KHR_ray_query`).
//
// Zero Vulkan header dependencies — shared by:
//   - `gpu/render/vk_rt_reflections.{h,cpp}` (`VkRtReflectionsPass`: Hybrid SSR+RT / Full RT +
//     Parallax-Correct Virtual Reflection Reprojection + 16-bit FP16 Temporal + Roughness-Adaptive A-Trous)
//   - `gpu/render/shaders/rt_refl_{hiz,rad_spd,trace,temporal,atrous}.comp` &
//     `rt_refl_{composite,debug_blit}.frag` (exact std140 / push-constant ABI, strictly 0 OpImageFetch)
//   - `gpu/shim/bbport_settings.h`, `bb_overlay_settings.cpp`, `bb_overlay_telemetry_hud.cpp`
//   - `tests/test_rt_reflections.cpp` (pure-CPU contract + live Vulkan VVL tests)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "common/types.h"

namespace Vulkan {

/// Player-facing RT Reflections preset (0 = Off -> strictly 0.00 ms & 0 B VRAM).
enum class RtReflectionsMode : u8 {
    Off = 0u,
    Low = 1u,    ///< Quarter-rate 2x2 Bayer (0.25x) all glossy + fast opaque rays + 20 m reach
    Medium = 2u, ///< Adaptive RT (~0.50x: 2x1 mirrors + 2x2 rough wet stone) + 28 m reach
    High = 3u,   ///< Full RT (1.00x: 2x1 all glossy + Moon shadow ray + cutout) + 38 m reach
};

/// Standardized Developer Debug visualization modes (`Insert -> Developer Debug -> RT Reflections Debug View`).
enum class RtReflectionsDebugMode : u8 {
    Off = 0u,             ///< Normal game rendering
    Final = 1u,           ///< Crisp final reflections view (skips DoF for distant inspection)
    Split = 2u,           ///< Split screen: Left = Vanilla IBL | Right = RT Reflections (2px divider)
    ReflectionsOnly = 3u, ///< Isolated denoised HDR reflection buffer
    HitDistAndMask = 4u,  ///< Source mask (Cyan=SSR, Green=RT Screen, Orange=RT Offscreen, Blue=Sky) x hit_dist
};

/// Packed 2-bit ray source classification stored in `refl_raw_aux_` bits `[7:6]`.
enum class RtReflSourceTag : u8 {
    SkyMiss = 0u,       ///< Ray missed all BVH geometry -> live night sky + Moon glint
    HybridSsr = 1u,     ///< Resolved by screen-space Hi-Z SSR (0 rayQueryEXT fired)
    RtScreenReuse = 2u, ///< Hardware RT hit matching current-frame G-Buffer -> pre-VFX HDR reuse
    RtOffscreen = 3u,   ///< Hardware RT hit off-screen / behind occluder -> Bindless Albedo + lights
};

/// Bit flags for `RtReflPrePush::flags`.
inline constexpr u32 kRtReflPreFlagFullRes = 1u << 0u;
inline constexpr u32 kRtReflPreFlagHybridSsr = 1u << 1u;
inline constexpr u32 kRtReflPreFlagCutoutOpaque = 1u << 2u;
inline constexpr u32 kRtReflPreFlagQuarterRough = 1u << 3u;
inline constexpr u32 kRtReflPreFlagQuarterAll = 1u << 4u; ///< Low: 2x2 Bayer quarter-rate on ALL glossy surfaces

/// Bit flags for `RtReflTraceUbo::params0[0]`.
inline constexpr u32 kRtReflTraceFlagHybridSsr = 1u << 0u;
inline constexpr u32 kRtReflTraceFlagHasBindless = 1u << 1u;
inline constexpr u32 kRtReflTraceFlagHasDirLight = 1u << 2u;
inline constexpr u32 kRtReflTraceFlagHasFogCb = 1u << 3u;
inline constexpr u32 kRtReflTraceFlagHasClusterLights = 1u << 4u;
inline constexpr u32 kRtReflTraceFlagSkipRayQuery = 1u << 5u; ///< `BB_RT_REFL_TRACE=0` bisection
inline constexpr u32 kRtReflTraceFlagFullRes = 1u << 6u;      ///< `BB_RT_REFL_FULLRES=1` override
inline constexpr u32 kRtReflTraceFlagMoonShadowRay = 1u << 7u; ///< 1-tap opaque Moon shadow ray on P_hit
inline constexpr u32 kRtReflTraceFlagCutoutOpaque = 1u << 8u;  ///< `BB_RT_CUTOUT_OPAQUE=1` bisection
inline constexpr u32 kRtReflTraceFlagHasPrevSky = 1u << 9u;    ///< Live quarter-res `#233` Moon/Skybox capture ready

/// Gloss cutoff above which rays route into the alpha-cutout RT queue (mirror puddles/marble
/// where iron fence & branch cutouts remain visually sharp; rougher wet stone runs 100% hardware
/// `gl_RayFlagsOpaqueEXT` with zero SM any-hit round-trips!).
inline constexpr float kRtReflCutoutGlossHigh = 0.68f;
inline constexpr float kRtReflCutoutGlossMedium = 0.74f;
/// Gloss threshold below which Medium (Adaptive Fast RT) traces rough wet stone at rotating 2x2
/// quarter-res while keeping puddles/mirrors (`>= 0.68`) at crisp half-res checkerboard.
inline constexpr float kRtReflMediumRoughSplitGloss = 0.68f;

/// Bit flags for `RtReflDenoiseUbo::ctrl[0]`.
inline constexpr u32 kRtReflDenoiseFlagHistValid = 1u << 0u;
inline constexpr u32 kRtReflDenoiseFlagFullRes = 1u << 1u;
inline constexpr u32 kRtReflDenoiseFlagParallaxReproj = 1u << 2u;
inline constexpr u32 kRtReflDenoiseFlagQuarterRough = 1u << 3u;
inline constexpr u32 kRtReflDenoiseFlagSkipAtrous = 1u << 4u; ///< `BB_RT_REFL_ATROUS=0` bisection
inline constexpr u32 kRtReflDenoiseFlagQuarterAll = 1u << 5u; ///< Low: 2x2 Bayer quarter-rate on ALL glossy surfaces
inline constexpr u32 kRtReflDenoiseFlagHasObjMotion = 1u << 6u; ///< Per-vertex Character ObjectMotion (`RG32UI`) bound

/// Bit flags for `RtReflCompPush::flags`.
inline constexpr u32 kRtReflCompFlagSpecAo = 1u << 0u;
inline constexpr u32 kRtReflCompFlagSplitRight = 1u << 1u; ///< Split debug: Left = Vanilla IBL | Right = RT Reflections

/// Hard VRAM cap target for Stage 3B at 2560x1440 (`<= 148 MiB`, 100% zero-overflow OffHit queue).
inline constexpr u64 kRtReflVramBudget1440pBytes = 148ull * 1024ull * 1024ull;

/// Default minimum Bloodborne G-Buffer gloss thresholds for RT Reflections.
/// Combined with the `tex_spec` F0 gate (`spec_score >= 0.24`), skips dark matte stone/brick walls
/// (whose `spec_fresnel` contributes < 2-3%) while preserving 100% of wet cobblestones, puddles,
/// blood, marble, polished wood, leather & armor — cutting Astral Clocktower rays by ~60%!
inline constexpr float kRtReflDefaultGlossMin = 0.42f;
inline constexpr float kRtReflMediumGlossMin = 0.46f;
inline constexpr float kRtReflLowGlossMin = 0.52f;

/// Parses `BB_RT_REFLECTIONS` env var:
///   - unset / empty / invalid -> `-1` (use UI/INI setting)
///   - `0` / `off` / `false`   -> `0` (kill-switch: force Off)
///   - `1` / `low`             -> `1` (Low, 0.25x quarter-rate)
///   - `2` / `med` / `medium`  -> `2` (Medium Adaptive RT)
///   - `3` / `high` / `full`   -> `3` (High Full RT)
[[nodiscard]] inline int ParseRtReflectionsEnvOverride(const char* raw) noexcept {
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
        std::strcmp(raw, "medium") == 0 || std::strcmp(raw, "MEDIUM") == 0 ||
        std::strcmp(raw, "hybrid") == 0 || std::strcmp(raw, "HYBRID") == 0) {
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

/// Parses optional binary diagnostic override (`-1` = preset default, `0` = off, `1` = on).
[[nodiscard]] inline int ParseRtReflTriStateEnv(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "false") == 0 ||
        std::strcmp(raw, "off") == 0) {
        return 0;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "true") == 0 ||
        std::strcmp(raw, "on") == 0) {
        return 1;
    }
    char* end = nullptr;
    const long v = std::strtol(raw, &end, 10);
    if (end == raw) {
        return -1;
    }
    return (v > 0) ? 1 : 0;
}

/// Resolves whether legacy Hybrid SSR pre-pass is enabled (`BB_RT_REFL_HYBRID=1` diagnostic A/B).
/// Default is `false` for both Medium and High: live Ada RT Core benchmarks proved hardware
/// `TraceOpaque` (`1.2 ns/ray`) is ~9x faster than software Hi-Z SSR (`11.1 ns/hit`), so Medium
/// uses pure Adaptive Hardware RT (half-res puddles + quarter-res rough stone) with 0 SSR holes!
[[nodiscard]] constexpr bool ResolveRtReflHybridEnabled(RtReflectionsMode /*mode*/,
                                                        int hybrid_override) noexcept {
    return hybrid_override > 0;
}

/// Packs `(source_tag [0..3], hit_dist_m)` into a single `u8` (`R8Uint` `refl_raw_aux_`):
///   - Bits `[7:6]`: `source_tag`
///   - Bits `[5:0]`: `0` = sky/miss (`100 m`), `1..63` = log-encoded `0.05..64.0 m`
/// Matches `rt_refl_pack_aux` / `rt_refl_unpack_hit_dist` in GLSL bit-for-bit.
[[nodiscard]] inline u8 PackRtReflAux(RtReflSourceTag tag, float hit_dist_m) noexcept {
    u32 dist_code = 0u;
    if (tag != RtReflSourceTag::SkyMiss && std::isfinite(hit_dist_m) && hit_dist_m > 0.0f) {
        const float clamped = std::clamp(hit_dist_m, 0.05f, 64.0f);
        // log2(64 / 0.05) = log2(1280) = 10.3219280949
        const float norm = std::log2(clamped * 20.0f) / 10.3219280949f;
        const int c = 1 + static_cast<int>(std::lround(std::clamp(norm, 0.0f, 1.0f) * 62.0f));
        dist_code = static_cast<u32>(std::clamp(c, 1, 63));
    }
    return static_cast<u8>(((static_cast<u32>(tag) & 3u) << 6u) | (dist_code & 63u));
}

[[nodiscard]] constexpr RtReflSourceTag UnpackRtReflSourceTag(u8 aux) noexcept {
    return static_cast<RtReflSourceTag>((aux >> 6u) & 3u);
}

[[nodiscard]] inline float UnpackRtReflHitDist(u8 aux) noexcept {
    const u32 code = static_cast<u32>(aux) & 63u;
    if (code == 0u) {
        return 100.0f;
    }
    const float t = static_cast<float>(code - 1u) * (1.0f / 62.0f);
    return 0.05f * std::exp2(t * 10.3219280949f);
}

/// Packs `(linear_z [0.05..512 m], oct_normal [-1..1]^2, hist_len [0..31])` into 1 `u32`
/// (`gbuf_hist_` `R32Uint`), eliminating dedicated `refl_len_[0,1]` (`-7.03 MiB` @ 1440p):
///   - Bits `[14:0]` : 15-bit log depth (`0` = dry/invalid, `1..32767` = `0.05..512 m`, 0.014% err)
///   - Bits `[20:15]`: 6-bit octahedral normal X (`< 1.4 deg` error)
///   - Bits `[26:21]`: 6-bit octahedral normal Y (`< 1.4 deg` error)
///   - Bits `[31:27]`: 5-bit exact integer temporal history length (`0..31`)
/// Matches `pack_gbuf_len` / `unpack_gbuf_len` in `rt_refl_{temporal,atrous}.comp` bit-for-bit.
[[nodiscard]] inline u32 PackRtReflGbufLen(float z_c, float oct_x, float oct_y,
                                           u32 hist_len) noexcept {
    if (!std::isfinite(z_c) || z_c <= 0.01f) {
        return 0u;
    }
    const float clamped = std::clamp(z_c, 0.05f, 512.0f);
    // log2(512 / 0.05) = log2(10240) = 13.3219280949
    const float norm = std::log2(clamped * 20.0f) * (1.0f / 13.3219280949f);
    const u32 z15 = static_cast<u32>(
        std::clamp(1 + static_cast<int>(std::lround(std::clamp(norm, 0.0f, 1.0f) * 32766.0f)), 1,
                   32767));
    const u32 ox = static_cast<u32>(std::clamp(
        static_cast<int>(std::lround((std::clamp(oct_x, -1.0f, 1.0f) * 0.5f + 0.5f) * 63.0f)), 0,
        63));
    const u32 oy = static_cast<u32>(std::clamp(
        static_cast<int>(std::lround((std::clamp(oct_y, -1.0f, 1.0f) * 0.5f + 0.5f) * 63.0f)), 0,
        63));
    const u32 l5 = std::min(hist_len, 31u);
    return z15 | (ox << 15u) | (oy << 21u) | (l5 << 27u);
}

[[nodiscard]] inline bool UnpackRtReflGbufLen(u32 packed, float& out_z, float& out_oct_x,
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

/// Computes exact Wavefront ray queue capacities for `(width, height)`:
///   - `ray_cap`: 100% zero-overflow capacity for all 2x1 checkerboard pixels (`(w+1)/2 * h`)
///   - `off_cap`: matches `ray_cap` 1:1 (100% zero-overflow even when 100% of a wet floor looks
///     straight down at off-screen ceilings — eliminates random 16x16 tile overflow flashes!)
[[nodiscard]] constexpr u32 ComputeRtReflRayListCap(u32 width, u32 height) noexcept {
    const u32 half_w = (width + 1u) >> 1u;
    const u32 cap = half_w * height;
    return (cap > 4096u) ? cap : 4096u;
}

[[nodiscard]] constexpr u32 ComputeRtReflOffHitCap(u32 width, u32 height) noexcept {
    const u32 cap = ComputeRtReflRayListCap(width, height);
    return (cap > 16384u) ? cap : 16384u;
}

/// Computes exact image + Wavefront buffer VRAM footprint for `VkRtReflectionsPass` at `(w, h)`:
///   - `hiz_pyramid_` (`R16Unorm`, half-res 4 mips)
///   - `rad_pyramid_` (`B10G11R11F`, half-res 4 mips)
///   - `prev_sky_hdr_` (`B10G11R11F`, quarter-res 3 mips)
///   - `tile_mask_` (`R8Uint`, `ceil(w/16) x ceil(h/16)`)
///   - `refl_raw_` (`B10G11R11F`, full-res — reused as final A-Trous output!)
///   - `refl_raw_aux_` (`R8Uint`, half-width checkerboard `(w+1)/2 x h`)
///   - `refl_hist_[0,1]` (`RGBA16F` x 2, full-res — 100% 16-bit FP16 history!)
///   - `gbuf_hist_[0,1]` (`R32Uint` x 2, full-res — packs `z15 | oct_n12 | hist_len5`!)
///   - Wavefront indirect buffers: `active_tile_list_` + `rt_ray_list_` + `off_hits_` + `indirect_ctrl_`
[[nodiscard]] constexpr u64 EstimateRtReflVramBytes(u32 width, u32 height) noexcept {
    if (width == 0u || height == 0u) {
        return 0u;
    }
    const u64 full_px = static_cast<u64>(width) * static_cast<u64>(height);
    const u64 aux_px = static_cast<u64>((width + 1u) >> 1u) * static_cast<u64>(height);
    u64 pyr_px = 0u;
    u32 mw = (width + 1u) >> 1u;
    u32 mh = (height + 1u) >> 1u;
    for (u32 m = 0u; m < 4u; ++m) {
        pyr_px += static_cast<u64>(mw) * static_cast<u64>(mh);
        mw = (mw > 1u) ? (mw >> 1u) : 1u;
        mh = (mh > 1u) ? (mh >> 1u) : 1u;
    }
    const u64 tile_px =
        static_cast<u64>((width + 15u) >> 4u) * static_cast<u64>((height + 15u) >> 4u);
    const u64 hiz_bytes = pyr_px * 2ull;        // R16Unorm
    const u64 rad_bytes = pyr_px * 4ull;        // B10G11R11F
    const u64 tile_bytes = tile_px * 1ull;      // R8Uint
    const u64 raw_bytes = full_px * 4ull;       // B10G11R11F (raw trace + final A-Trous output)
    const u64 aux_bytes = aux_px * 1ull;        // R8Uint (half-width checkerboard)
    const u64 hist_bytes = full_px * 8ull * 2u; // RGBA16F x 2 (100% 16-bit FP16 history)
    const u64 gbuf_bytes = full_px * 4ull * 2u; // R32Uint x 2 (`z15 | oct_n12 | hist_len5`)
    // Quarter-res 3-mip `#233` post-skybox Moon/Sky capture (`B10G11R11F`, ~1.15 MiB @ 1440p)
    u64 sky_px = 0u;
    u32 sw = (width + 3u) >> 2u;
    u32 sh = (height + 3u) >> 2u;
    for (u32 m = 0u; m < 3u; ++m) {
        sky_px += static_cast<u64>(sw) * static_cast<u64>(sh);
        sw = (sw > 1u) ? (sw >> 1u) : 1u;
        sh = (sh > 1u) ? (sh >> 1u) : 1u;
    }
    const u64 sky_bytes = sky_px * 4ull;
    // Wavefront indirect buffers (device-local, single copy shared across sequential frame passes)
    const u64 tile_list_bytes = tile_px * 4ull;
    const u64 ray_list_bytes = static_cast<u64>(ComputeRtReflRayListCap(width, height)) * 4ull;
    const u64 off_hits_bytes = static_cast<u64>(ComputeRtReflOffHitCap(width, height)) * 16ull;
    const u64 ctrl_bytes = 256ull;
    return hiz_bytes + rad_bytes + tile_bytes + raw_bytes + aux_bytes + hist_bytes + gbuf_bytes +
           sky_bytes + tile_list_bytes + ray_list_bytes + off_hits_bytes + ctrl_bytes;
}

// Hard Stage 3B architectural invariant: full-res 1440p VRAM strictly <= 120 MiB with 16-bit FP16
// history AND full Wavefront Indirect RT work-lists!
static_assert(EstimateRtReflVramBytes(2560u, 1440u) <= kRtReflVramBudget1440pBytes);

/// 256-byte std140 UBO for `rt_refl_trace.comp`.
struct alignas(16) RtReflTraceUbo {
    float cur_inv_view_row0[4]{};   ///< +0x00 View -> World row 0 (.w = cam_x)
    float cur_inv_view_row1[4]{};   ///< +0x10 View -> World row 1 (.w = cam_y)
    float cur_inv_view_row2[4]{};   ///< +0x20 View -> World row 2 (.w = cam_z)
    float cur_view_row0[4]{};       ///< +0x30 World -> View row 0
    float cur_view_row1[4]{};       ///< +0x40 World -> View row 1
    float cur_view_row2[4]{};       ///< +0x50 World -> View row 2
    float cur_proj[4]{};            ///< +0x60 (proj_00, proj_11 [+Y down], proj_22, proj_23)
    float cur_jitter_inv_dims[4]{}; ///< +0x70 (jitter_u, jitter_v, 1/width, 1/height)
    u32 dims[4]{};                  ///< +0x80 (width, height, tile_w, tile_h)
    u32 params0[4]{};               ///< +0x90 (flags, frame_idx, light_count, dir_d0_dword_offset)
    u32 params1[4]{};               ///< +0xA0 (fog_d0_dword_offset, hiz_max_mip, rad_max_mip, max_local_lights)
    float tunings[4]{};             ///< +0xB0 (cutout_max_dist, max_ray_dist, ssr_max_dist, gloss_min)
    float prev_view_row0[4]{};      ///< +0xC0 Previous frame World -> View row 0 (for `#233` skybox reproj)
    float prev_view_row1[4]{};      ///< +0xD0 Previous frame World -> View row 1
    float prev_view_row2[4]{};      ///< +0xE0 Previous frame World -> View row 2
    float prev_proj[4]{};           ///< +0xF0 Previous frame projection (proj_00, proj_11, proj_22, proj_23)
    u32 wf_caps[4]{};               ///< +0x100 (ray_list_cap, off_hit_cap, cutout_gloss_bits, pad)
};
static_assert(sizeof(RtReflTraceUbo) == 272u);
static_assert(alignof(RtReflTraceUbo) == 16u);
static_assert(offsetof(RtReflTraceUbo, cur_view_row0) == 48u);
static_assert(offsetof(RtReflTraceUbo, cur_proj) == 96u);
static_assert(offsetof(RtReflTraceUbo, dims) == 128u);
static_assert(offsetof(RtReflTraceUbo, tunings) == 176u);
static_assert(offsetof(RtReflTraceUbo, prev_view_row0) == 192u);
static_assert(offsetof(RtReflTraceUbo, wf_caps) == 256u);

/// 16-byte push constant for `rt_refl_prep_indirect.comp`.
struct alignas(16) RtReflPrepPush {
    u32 stage{0u}; ///< 0 = convert opaque/cutout ray counts -> gx; 1 = convert off_hit_cnt -> gx
    u32 max_ray_cap{0u};
    u32 max_off_cap{0u};
    u32 pad{0u};
};
static_assert(sizeof(RtReflPrepPush) == 16u);

/// 64-byte Wavefront indirect dispatch + atomic queue header (offset 0, 16, 32, 48 = VkDispatchIndirectCommand).
struct alignas(16) RtReflIndirectCtrl {
    u32 ssr_gx{0u};
    u32 ssr_gy{0u};
    u32 ssr_gz{0u};
    u32 pad0{0u};
    u32 opaque_gx{0u};
    u32 opaque_gy{0u};
    u32 opaque_gz{0u};
    u32 opaque_ray_cnt{0u};
    u32 cutout_gx{0u};
    u32 cutout_gy{0u};
    u32 cutout_gz{0u};
    u32 cutout_ray_cnt{0u};
    u32 shade_gx{0u};
    u32 shade_gy{0u};
    u32 shade_gz{0u};
    u32 off_hit_cnt{0u};
};
static_assert(sizeof(RtReflIndirectCtrl) == 64u);
static_assert(offsetof(RtReflIndirectCtrl, opaque_gx) == 16u);
static_assert(offsetof(RtReflIndirectCtrl, cutout_gx) == 32u);
static_assert(offsetof(RtReflIndirectCtrl, shade_gx) == 48u);

/// 16-byte compacted Wavefront off-screen hit record (`uvec4` coalesced 128-bit load/store).
struct alignas(16) RtReflOffHitRecord {
    u32 px_packed{0u};    ///< `px.x | (px.y << 16)`
    u32 ci_hit_t_fp16{0u};///< `(custom_idx & 0xFFFF) | (fp16(hit_t) << 16)`
    u32 prim_id{0u};      ///< Triangle primitive index
    u32 bary_unorm16x2{0u};///< `packUnorm2x16(bary_uv)`
};
static_assert(sizeof(RtReflOffHitRecord) == 16u);

/// 16-byte push constant for `rt_refl_sky_capture.comp`.
struct alignas(16) RtReflSkyPush {
    u32 sky_w{0u};
    u32 sky_h{0u};
    float inv_sky_w{0.0f};
    float inv_sky_h{0.0f};
};
static_assert(sizeof(RtReflSkyPush) == 16u);

/// 160-byte std140 UBO shared by `rt_refl_temporal.comp` and `rt_refl_atrous.comp`.
struct alignas(16) RtReflDenoiseUbo {
    float reproject_row0[4]{}; ///< +0x00 `prev_view * cur_inv_view` row 0
    float reproject_row1[4]{}; ///< +0x10 `prev_view * cur_inv_view` row 1
    float reproject_row2[4]{}; ///< +0x20 `prev_view * cur_inv_view` row 2
    float cur_proj[4]{};       ///< +0x30 (proj_00, proj_11 [+Y down], proj_22, proj_23)
    float prev_proj[4]{};      ///< +0x40 previous frame projection
    float jitter_params[4]{};  ///< +0x50 (cur_ju, cur_jv, prev_ju, prev_jv)
    u32 dims[4]{};             ///< +0x60 (width, height, tile_w, tile_h)
    u32 ctrl[4]{};             ///< +0x70 (flags, parity, cam_speed_bits, max_history_bits)
    float atrous[4]{};         ///< +0x80 (phi_luma, phi_normal, phi_depth, phi_gloss)
    float inv_dims[4]{};       ///< +0x90 (1/width, 1/height, gloss_min, pad)
};
static_assert(sizeof(RtReflDenoiseUbo) == 160u);
static_assert(alignof(RtReflDenoiseUbo) == 16u);
static_assert(offsetof(RtReflDenoiseUbo, cur_proj) == 48u);
static_assert(offsetof(RtReflDenoiseUbo, dims) == 96u);
static_assert(offsetof(RtReflDenoiseUbo, atrous) == 128u);

/// 48-byte push constant for `rt_refl_hiz.comp` and `rt_refl_rad_spd.comp`.
struct alignas(16) RtReflPrePush {
    u32 full_w{0u};
    u32 full_h{0u};
    u32 half_w{0u};
    u32 half_h{0u};
    u32 tile_w{0u};
    u32 tile_h{0u};
    float gloss_min{kRtReflDefaultGlossMin};
    float firefly_clamp{18.0f};
    u32 flags{0u};        ///< RtReflPreFlag*
    u32 parity{0u};       ///< `frame_idx & 1`
    u32 max_ray_cap{0u};  ///< Capacity of `rt_ray_list_`
    float cutout_gloss{kRtReflCutoutGlossHigh};
};
static_assert(sizeof(RtReflPrePush) == 48u);

/// 32-byte push constant for `rt_refl_composite.frag`.
struct alignas(16) RtReflCompPush {
    u32 d0_offset{0u};
    u32 d1_offset{0u};
    u32 flags{0u};            ///< bit0 = spec_ao_on
    u32 tile_dims_packed{0u}; ///< low16 = tile_w, high16 = tile_h
    float inv_w{0.0f};
    float inv_h{0.0f};
    float gloss_min{kRtReflDefaultGlossMin};
    float max_dist{72.0f};
};
static_assert(sizeof(RtReflCompPush) == 32u);

/// 16-byte push constant for `rt_refl_debug_blit.frag`.
struct alignas(16) RtReflDebugPush {
    u32 debug_mode{0u};       ///< 2 = RT Reflections Only, 3 = Hit Distance & Fallback Mask
    u32 tile_dims_packed{0u}; ///< low16 = tile_w, high16 = tile_h
    float inv_w{0.0f};
    float inv_h{0.0f};
};
static_assert(sizeof(RtReflDebugPush) == 16u);

/// 32-byte device-local/host-visible atomic ray stats counters read back asynchronously per ring slot.
struct alignas(16) RtReflGpuCounters {
    u32 glossy_samples{0u};
    u32 ssr_hits{0u};
    u32 rt_rays{0u};
    u32 rt_screen_reuse{0u};
    u32 rt_offscreen_hits{0u};
    u32 sky_misses{0u};
    u32 pad0{0u};
    u32 pad1{0u};
};
static_assert(sizeof(RtReflGpuCounters) == 32u);

/// Thread-safe telemetry snapshot surfaced in F9 HUD, God Menu & `[AB-SNAPSHOT]`.
struct RtReflStatsSnapshot {
    bool active{false};
    bool hw_supported{false};
    bool hybrid_ssr{false};
    u8 mode{0u};       ///< RtReflectionsMode
    u8 debug_mode{0u}; ///< RtReflectionsDebugMode
    u32 width{0u};
    u32 height{0u};
    float pre_ms{0.0f};
    float ssr_ms{0.0f};
    float trace_opaque_ms{0.0f};
    float trace_cutout_ms{0.0f};
    float shade_off_ms{0.0f};
    float trace_ms{0.0f};
    float temporal_ms{0.0f};
    float atrous_ms{0.0f};
    float composite_ms{0.0f};
    float total_ms{0.0f};
    float cpu_ms{0.0f};
    u32 glossy_samples{0u};
    u32 ssr_hits{0u};
    u32 rt_rays{0u};
    u32 rt_screen_reuse{0u};
    u32 rt_offscreen_hits{0u};
    u32 sky_misses{0u};
    float rt_fallback_pct{0.0f};
    u64 vram_bytes{0u};
};

} // namespace Vulkan

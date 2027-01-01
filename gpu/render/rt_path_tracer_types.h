// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3B (v1.3.9-beta): Unified Multi-Bounce Path Tracer + ReSTIR GI Contracts & Pure CPU
// Helpers (zero Vulkan headers — 100% standalone unit-testable).
//
// Shared across:
//   - `VkPathTracerPass` (`vk_rt_path_tracer.{h,cpp}`): unified 6-pass multi-bounce integrator
//     combining 1st-bounce Diffuse (`ReSTIR GI` temporal + Bitterli Pairwise-MIS spatial reuse),
//     glossy Specular (`GGX VNDF` importance sampling + parallax virtual-hit reprojection), live
//     `VkRtRadianceHashGrid` (`PT-3A`) 2nd/3rd/infinite-bounce lookup + 360-deg off-screen hit
//     injection, and full-res joint-bilateral PBR composite (with 0% `env_spec_scale` IBL strip).
//   - `rt_pt_{common.glsl,trace.comp,restir_gi_temporal.comp,restir_gi_spatial.comp,
//            denoise_temporal.comp,denoise_atrous.comp,composite.frag}`.
//   - `tests/test_rt_path_tracer.cpp` (pure-CPU ABI + VRAM budget + SPIR-V + live VVL GPU test).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "common/types.h"

namespace Vulkan {

/// Hard DeviceLocal VRAM budget for `VkPathTracerPass` at 2560x1440 (`<= 140 MiB`; `0 B` when Off).
/// Leaves plenty of headroom inside the combined 220 MiB PT-3B/3C budget while releasing ~244 MiB
/// of redundant Hybrid RT targets (`RT Reflections` + `RTAO` + `RT-GI`).
inline constexpr u64 kRtPathTracerVramBudget1440pBytes = 140ull * 1024ull * 1024ull;

/// Default half-res tracing bounds & mode IDs.
enum class RtPathTracerMode : u8 {
    Off = 0,
    Low = 1,    ///< Half-res 1-bounce Diffuse ReSTIR GI + Checkerboard GGX Specular + Hash Read
    Medium = 2, ///< Half-res 2-bounce Diffuse ReSTIR GI + Full-Half GGX Specular + Hash Read/Write
    High = 3,   ///< Half-res 2-cand RIS Diffuse ReSTIR GI + Full-Half GGX Specular + 2nd-Bounce Shadow + Hash R/W
};

enum class RtPathTracerDebugMode : u8 {
    Final = 0,            ///< Full PBR Path Traced additive composite onto Direct Moon + ReSTIR DI
    Split = 1,            ///< Left: Direct Only (Moon + ReSTIR DI) | Right: Full Path Traced
    IndirectDiffuse = 2,  ///< X-Ray: Denoised Multi-Bounce Diffuse GI Only
    IndirectSpecular = 3, ///< X-Ray: Denoised GGX VNDF Specular Reflections Only
    CombinedIndirect = 4, ///< X-Ray: Combined Diffuse + Specular Indirect Radiance
    HashBounceSource = 5, ///< X-Ray: Source/Bounce visualizer (Green=HashCache, Blue=1stBounce, Yellow=Sky)
};

/// `RtPathTracerUbo::params0[0]` feature/control bitmask.
inline constexpr u32 kRtPtFlagHasBindless      = 1u << 0u;
inline constexpr u32 kRtPtFlagHasDirLight      = 1u << 1u;
inline constexpr u32 kRtPtFlagHasFogCb         = 1u << 2u;
inline constexpr u32 kRtPtFlagHasClusterLights = 1u << 3u;
inline constexpr u32 kRtPtFlagHasHashGridRead  = 1u << 4u;
inline constexpr u32 kRtPtFlagHasHashGridWrite = 1u << 5u;
inline constexpr u32 kRtPtFlagHistValid        = 1u << 6u;
inline constexpr u32 kRtPtFlagMoonShadowBounce = 1u << 7u;
inline constexpr u32 kRtPtFlagTwoCandDiffRis   = 1u << 8u;
inline constexpr u32 kRtPtFlagCheckerSpec      = 1u << 9u;
inline constexpr u32 kRtPtFlagSkipRayQuery     = 1u << 10u;
inline constexpr u32 kRtPtFlagCutoutOpaque     = 1u << 11u;
inline constexpr u32 kRtPtFlagHasObjMotion     = 1u << 12u;
inline constexpr u32 kRtPtFlagDebugSourceTag   = 1u << 13u;
inline constexpr u32 kRtPtFlagHasFullHdr       = 1u << 14u;

/// `RtPathTracerCompPush::flags` bitmask.
inline constexpr u32 kRtPtCompFlagSplitRight   = 1u << 0u;
inline constexpr u32 kRtPtCompFlagDebugMask    = 0x0Fu << 1u; // bits [4:1] = RtPathTracerDebugMode
inline constexpr u32 kRtPtCompFlagHasDepth     = 1u << 5u;
inline constexpr u32 kRtPtCompFlagHasSpecScale = 1u << 24u;

/// Compact 32-byte world-space `ReSTIR GI` reservoir (`2 x uvec4`, `alignof == 16`):
///   - `w0.xyz`: exact fp32 world-space 1st-bounce sample position `x_s` (or ray dir if sky miss)
///   - `w0.w`:   `packHalf2x16(Lo.rg)` (outgoing radiance at `x_s` towards `x_v`, clamped `<= 32.0`)
///   - `w1.x`:   `packHalf2x16(Lo.b, float(M))` (blue radiance + exact integer sample count `M <= 2048`)
///   - `w1.y`:   `floatBitsToUint(W)` (full fp32 unbiased contribution weight `W`)
///   - `w1.z`:   `oct16(N_s)` in low 16 bits | `flags` in high 16 bits (bit0=valid, bit1=sky, bit2=hash_hit)
///   - `w1.w`:   `floatBitsToUint(hit_t)` (exact distance `|x_s - x_v|` for fast Jacobian & debugging)
struct alignas(16) GpuRestirGiReservoir {
    u32 w0[4]{};
    u32 w1[4]{};
};
static_assert(sizeof(GpuRestirGiReservoir) == 32u,
              "GpuRestirGiReservoir must be exactly 32 bytes (2 x uvec4)");
static_assert(alignof(GpuRestirGiReservoir) == 16u);

/// 320-byte std140 UBO shared across `rt_pt_{trace,restir_gi_temporal,restir_gi_spatial,
/// denoise_temporal,denoise_atrous}.comp`.
struct alignas(16) RtPathTracerUbo {
    float cur_inv_view_row0[4]{};   ///< +0x000: current view->world row 0 (w = cam_x)
    float cur_inv_view_row1[4]{};   ///< +0x010: current view->world row 1 (w = cam_y)
    float cur_inv_view_row2[4]{};   ///< +0x020: current view->world row 2 (w = cam_z)
    float cur_view_row0[4]{};       ///< +0x030: current world->view row 0
    float cur_view_row1[4]{};       ///< +0x040: current world->view row 1
    float cur_view_row2[4]{};       ///< +0x050: current world->view row 2
    float cur_proj[4]{};            ///< +0x060: x_scale, y_scale (+Y down), proj_z, proj_w
    float prev_view_row0[4]{};      ///< +0x070: previous world->view row 0
    float prev_view_row1[4]{};      ///< +0x080: previous world->view row 1
    float prev_view_row2[4]{};      ///< +0x090: previous world->view row 2
    float prev_proj[4]{};           ///< +0x0a0: prev x_scale, y_scale, proj_z, proj_w
    float jitter_inv_half[4]{};     ///< +0x0b0: xy = cur_jitter_uv, zw = 1/half_w, 1/half_h
    float prev_jitter_inv_full[4]{};///< +0x0c0: xy = prev_jitter_uv, zw = 1/full_w, 1/full_h
    u32 dims[4]{};                  ///< +0x0d0: half_w, half_h, full_w, full_h
    u32 params0[4]{};               ///< +0x0e0: flags, frame_idx, light_count, dir_d0_dword_offset
    u32 params1[4]{};               ///< +0x0f0: fog_d0_dword_offset, max_local_lights, hash_cap_mask, spatial_taps
    float tunings0[4]{};            ///< +0x100: max_ray_dist_m, spec_gloss_min, sky_scale, multi_bounce_gain
    float tunings1[4]{};            ///< +0x110: firefly_diff, firefly_spec, temporal_m_max, spatial_radius_px
    float tunings2[4]{};            ///< +0x120: cutout_max_dist_m, bounce_intensity, dark_floor, pad
    u32 step_ctrl[4]{};             ///< +0x130: reserved / debug_mode / mode / pad
};
static_assert(sizeof(RtPathTracerUbo) == 320u, "RtPathTracerUbo must be exactly 320 bytes");
static_assert(alignof(RtPathTracerUbo) == 16u);
static_assert(offsetof(RtPathTracerUbo, prev_view_row0) == 0x70u);
static_assert(offsetof(RtPathTracerUbo, dims) == 0xD0u);
static_assert(offsetof(RtPathTracerUbo, tunings0) == 0x100u);
static_assert(offsetof(RtPathTracerUbo, step_ctrl) == 0x130u);

/// 16-byte push constant for `rt_pt_denoise_atrous.comp`.
struct RtPathTracerAtrousPush {
    u32 step_size{1u};
    u32 pass_idx{0u};
    float phi_diff{1.2f};
    float phi_spec{0.9f};
};
static_assert(sizeof(RtPathTracerAtrousPush) == 16u);

/// 64-byte push constant for `rt_pt_composite.frag` (full-res bilateral upsample + Bloodborne PBR).
struct alignas(16) RtPathTracerCompPush {
    float cur_inv_view_row0[4]{}; ///< +0x00: view->world row 0 (w = cam_x)
    float cur_inv_view_row1[4]{}; ///< +0x10: view->world row 1 (w = cam_y)
    float cur_inv_view_row2[4]{}; ///< +0x20: view->world row 2 (w = cam_z)
    float cur_proj[4]{};          ///< +0x30: x_scale, y_scale, proj_z, proj_w
    float inv_half_w{0.0f};       ///< +0x40
    float inv_half_h{0.0f};       ///< +0x44
    float jitter_x{0.0f};         ///< +0x48
    float jitter_y{0.0f};         ///< +0x4c
    float bounce_intensity{1.0f}; ///< +0x50
    float max_dist{140.0f};       ///< +0x54
    float dark_floor{0.008f};     ///< +0x58
    u32 flags{0u};                ///< +0x5c
};
static_assert(sizeof(RtPathTracerCompPush) == 96u,
              "RtPathTracerCompPush must be exactly 96 bytes");
static_assert(alignof(RtPathTracerCompPush) == 16u);

/// 32-byte GPU readback counters written by `rt_pt_trace` & `rt_pt_restir_gi_spatial`.
struct RtPathTracerGpuCounters {
    u32 diff_rays{0u};
    u32 spec_rays{0u};
    u32 hash_hits{0u};
    u32 hash_writes{0u};
    u32 sky_misses{0u};
    u32 spatial_confirm_rays{0u};
    u32 bounce_shadow_rays{0u};
    u32 pad{0u};
};
static_assert(sizeof(RtPathTracerGpuCounters) == 32u);

/// Live telemetry snapshot published for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
struct RtPathTracerStatsSnapshot {
    bool hw_supported{false};
    bool active{false};
    u8 mode{0u};
    u8 debug_mode{0u};
    u32 half_w{0u};
    u32 half_h{0u};
    u32 diff_rays{0u};
    u32 spec_rays{0u};
    u32 hash_hits{0u};
    u32 hash_writes{0u};
    u32 sky_misses{0u};
    u32 spatial_confirm_rays{0u};
    u32 bounce_shadow_rays{0u};
    u64 vram_bytes{0u};
    float ms_trace{0.0f};
    float ms_restir_temp{0.0f};
    float ms_restir_spat{0.0f};
    float ms_denoise_temp{0.0f};
    float ms_denoise_atrous{0.0f};
    float ms_composite{0.0f};

    [[nodiscard]] float TotalMs() const noexcept {
        return ms_trace + ms_restir_temp + ms_restir_spat + ms_denoise_temp + ms_denoise_atrous +
               ms_composite;
    }

    [[nodiscard]] float HashHitPct() const noexcept {
        const u32 denom = diff_rays + spec_rays;
        return (denom > 0u) ? (100.0f * static_cast<float>(hash_hits) / static_cast<float>(denom))
                            : 0.0f;
    }

    /// True Hash Grid hit rate over geometry hits only (excluding open sky misses).
    [[nodiscard]] float HashGeoHitPct() const noexcept {
        const u32 total = diff_rays + spec_rays;
        const u32 geo_hits = (total > sky_misses) ? (total - sky_misses) : 0u;
        if (geo_hits == 0u) {
            return 0.0f;
        }
        const float pct = 100.0f * static_cast<float>(hash_hits) / static_cast<float>(geo_hits);
        return (pct > 100.0f) ? 100.0f : pct;
    }

    [[nodiscard]] float SkyMissPct() const noexcept {
        const u32 total = diff_rays + spec_rays;
        return (total > 0u) ? (100.0f * static_cast<float>(sky_misses) / static_cast<float>(total))
                            : 0.0f;
    }
};

/// Computes exact half-resolution dimensions (`ceil(full / 2)`, minimum `1`).
[[nodiscard]] constexpr u32 ComputeRtPtHalfDim(u32 full_dim) noexcept {
    return (full_dim + 1u) >> 1u;
}

/// Exact 1440p (`1280x720 = 921,600` half-px) DeviceLocal VRAM footprint:
///   - `gi_res_work_` + `gi_res_hist_` (`2 x 32 B`):             `56.25 MiB`
///   - `raw_diff_` + `raw_spec_` (`2 x 8 B`, `RGBA16F`):         `14.06 MiB`
///   - `diff_hist_[2]` + `spec_hist_[2]` (`4 x 8 B`, `RGBA16F`): `28.125 MiB` (pure pre-spatial history!)
///   - `diff_ping_` + `spec_ping_` (`2 x 8 B`, `RGBA16F`):       `14.06 MiB` (A-Trous ping-pong & final!)
///   - `gbuf_hist_[2]` (`2 x 8 B`, `RG32Uint`):                  `14.06 MiB`
///   - **TOTAL = `126.56 MiB` @ 1440p (`<= 140 MiB` budget; `0 B` when Off)**
[[nodiscard]] constexpr u64 ComputeRtPathTracerVramBytes(u32 full_w, u32 full_h) noexcept {
    const u64 hw = ComputeRtPtHalfDim(full_w);
    const u64 hh = ComputeRtPtHalfDim(full_h);
    const u64 half_px = hw * hh;
    const u64 res_bytes = 2ull * half_px * sizeof(GpuRestirGiReservoir); // 64 B/half-px
    const u64 img_bytes = 10ull * half_px * 8ull;                        // 10 x 8 B/half-px
    return res_bytes + img_bytes;
}

static_assert(ComputeRtPathTracerVramBytes(2560u, 1440u) == 132710400ull,
              "1440p VkPathTracerPass VRAM must be exactly 126.56 MiB");
static_assert(ComputeRtPathTracerVramBytes(2560u, 1440u) <= kRtPathTracerVramBudget1440pBytes,
              "PT-3B VkPathTracerPass VRAM must stay strictly within 140 MiB budget @ 1440p");

/// Parses `BB_RT_PATH_TRACER` env override (`0`/`off` -> 0, `1`/`low` -> 1, `2`/`med` -> 2,
/// `3`/`high` -> 3, unset -> -1).
[[nodiscard]] inline int ParseRtPathTracerEnvOverride(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0) {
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
        std::strcmp(raw, "HIGH") == 0) {
        return 3;
    }
    return -1;
}

/// Physically bounded 2015 Bloodborne dark-albedo bounce calibration (matches `rt_pt_common.glsl`).
/// Guarantees `<= 0.88` energy conservation while lifting dark 2015 stone/brick diffuse textures.
[[nodiscard]] inline float CalibrateBounceAlbedoChannel(float c) noexcept {
    const float clamped = std::clamp(c, 0.0f, 1.0f);
    if (clamped <= 1e-6f) {
        return 0.0f;
    }
    return std::clamp(std::pow(clamped, 0.82f) * 1.25f, 0.0f, 0.88f);
}

} // namespace Vulkan

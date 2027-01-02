// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2B (v1.3.9-beta): Full Path Tracing Unified Emissive Light Pool Contracts &
// Pure CPU Helpers (zero Vulkan headers — 100% standalone unit-testable).
//
// Shared across:
//   - `VkRtAccelManager` (`vk_rt_accel.{h,cpp}`): builds per-frame `GpuEmissiveMeshJob[]` over
//     emissive TLAS instances (`kRtMetaFlagEmissive`).
//   - `VkRtEmissivePool` (`vk_rt_emissive_pool.{h,cpp}`): extracts glowing emissive triangles on
//     GPU (`rt_emissive_mesh_extract.comp`), merges live 3D fire/torch emitters from
//     `FireHeatHazeTracker`, and builds a normalized GPU flux-weighted CDF
//     (`rt_emissive_build_cdf.comp`) ready for PT-2C `ReSTIR DI` importance sampling.
//   - `rt_bvh_debug.comp` (Mode 6: `Emissive Lights` live visualizer) & Developer Debug / HUD.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "common/types.h"

namespace Vulkan {

inline constexpr u32 kMaxRtEmissiveLights = 8192u;
inline constexpr u32 kMaxRtEmissiveFireLights = 256u;
inline constexpr u32 kMaxRtEmissiveDynSpheres = 64u; ///< Dynamic chr/cloth/obj compact mesh spheres
inline constexpr u32 kMaxRtEmissiveMeshJobs = 512u;
inline constexpr float kRtEmissiveExtractRadiusM = 96.0f;
inline constexpr float kRtEmissiveMinLuma = 0.03f;
inline constexpr float kRtEmissivePi = 3.14159265358979323846f;

// `GpuEmissiveLight` flags bitfield (stored in `e2_or_ext[3]` via `bit_cast<float>`).
inline constexpr u32 kRtEmissiveFlagSphere = 1u << 0;
inline constexpr u32 kRtEmissiveSourceShift = 1u;
inline constexpr u32 kRtEmissiveSourceMask = 0x7u << kRtEmissiveSourceShift;
inline constexpr u32 kRtEmissiveFlagTwoSided = 1u << 4;

inline constexpr u32 kRtEmissiveSourceMesh = 0u;
inline constexpr u32 kRtEmissiveSourceFirePlume = 1u;
inline constexpr u32 kRtEmissiveSourceTorch = 2u;
inline constexpr u32 kRtEmissiveSourceVfxGlow = 3u;  ///< 2-MRT bloom VFX (candles, headstone glow, magic)
inline constexpr u32 kRtEmissiveSourceBtlDebug = 4u; ///< Mode 6 debug overlay only (flux=0 -> excluded from CDF)
inline constexpr u32 kRtEmissiveSourceDynMesh = 5u;  ///< Compact dynamic chr/cloth/obj emissive mesh sphere

[[nodiscard]] constexpr u32 PackRtEmissiveFlags(bool is_sphere, u32 source_kind,
                                                bool two_sided = false) noexcept {
    return (is_sphere ? kRtEmissiveFlagSphere : 0u) |
           ((source_kind & 0x7u) << kRtEmissiveSourceShift) |
           (two_sided ? kRtEmissiveFlagTwoSided : 0u);
}

[[nodiscard]] constexpr bool IsRtEmissiveSphere(u32 flags) noexcept {
    return (flags & kRtEmissiveFlagSphere) != 0u;
}

[[nodiscard]] constexpr u32 UnpackRtEmissiveSource(u32 flags) noexcept {
    return (flags & kRtEmissiveSourceMask) >> kRtEmissiveSourceShift;
}

/// Unified 64-byte (`4 x vec4`) emissive light record consumed by PT-2B Debug View and
/// PT-2C `ReSTIR DI` importance sampling (1:1 ABI with `rt_emissive_*.comp` & `rt_bvh_debug.comp`).
struct alignas(16) GpuEmissiveLight {
    float v0_or_center[4]{0.0f, 0.0f, 0.0f, 0.0f}; ///< +0x00: xyz=v0/center, w=area(Tri) or radius(Sphere)
    float e1_or_dir[4]{0.0f, 0.0f, 0.0f, 0.0f};    ///< +0x10: xyz=(v1-v0) or up_axis, w=radiant flux
    float e2_or_ext[4]{0.0f, 0.0f, 0.0f, 0.0f};    ///< +0x20: xyz=(v2-v0) or half_height, w=bit_cast(flags)
    float radiance_nrm[4]{0.0f, 0.0f, 0.0f, 0.0f}; ///< +0x30: xyz=linear HDR radiance Le, w=bit_cast(oct16 nrm)
};
static_assert(sizeof(GpuEmissiveLight) == 64u, "GpuEmissiveLight must be exactly 64 bytes");
static_assert(alignof(GpuEmissiveLight) == 16u, "GpuEmissiveLight must be 16-byte aligned");
static_assert(offsetof(GpuEmissiveLight, v0_or_center) == 0x00u);
static_assert(offsetof(GpuEmissiveLight, e1_or_dir) == 0x10u);
static_assert(offsetof(GpuEmissiveLight, e2_or_ext) == 0x20u);
static_assert(offsetof(GpuEmissiveLight, radiance_nrm) == 0x30u);

/// 64-byte GPU header SSBO populated atomically by `rt_emissive_mesh_extract.comp` and
/// finalized by `rt_emissive_build_cdf.comp` (also copied to 64 B host readback for HUD stats).
struct alignas(16) GpuEmissiveHeader {
    u32 total_count{0u};     ///< +0x00: Final active lights in `lights[0..total_count-1]`
    u32 mesh_tri_count{0u};  ///< +0x04: Glowing emissive triangles extracted from TLAS
    u32 fire_count{0u};      ///< +0x08: Live 3D fire/torch sphere emitters appended after mesh tris
    u32 overflow_count{0u};  ///< +0x0c: Excess mesh triangles dropped due to `kMaxRtEmissiveLights` cap
    float total_flux{0.0f};  ///< +0x10: Total radiant flux across all active lights (CDF denominator)
    float mesh_flux{0.0f};   ///< +0x14: Radiant flux from emissive mesh triangles
    float fire_flux{0.0f};   ///< +0x18: Radiant flux from live fire/torch emitters
    float max_radiance{0.0f};///< +0x1c: Peak linear luminance across active lights
    u32 cdf_count{0u};       ///< +0x20: Valid prefix-sum entries in `cdf[0..cdf_count-1]`
    u32 frame_index{0u};     ///< +0x24: Monotonic build frame counter
    u32 job_count{0u};       ///< +0x28: Number of emissive TLAS mesh instances scanned this frame
    u32 flags{0u};           ///< +0x2c: Bit 0 = valid
    float cam_pos_radius[4]{0.0f, 0.0f, 0.0f, kRtEmissiveExtractRadiusM}; ///< +0x30
};
static_assert(sizeof(GpuEmissiveHeader) == 64u, "GpuEmissiveHeader must be exactly 64 bytes");
static_assert(alignof(GpuEmissiveHeader) == 16u, "GpuEmissiveHeader must be 16-byte aligned");
static_assert(offsetof(GpuEmissiveHeader, total_flux) == 0x10u);
static_assert(offsetof(GpuEmissiveHeader, cdf_count) == 0x20u);
static_assert(offsetof(GpuEmissiveHeader, cam_pos_radius) == 0x30u);

/// 16-byte per-emissive-TLAS-instance work item consumed by `rt_emissive_mesh_extract.comp`.
struct alignas(16) GpuEmissiveMeshJob {
    u32 meta_idx{0u};   ///< +0x00: Index into `RtInstanceMeta[]`
    u32 inst_idx{0u};   ///< +0x04: Index into `VkAccelerationStructureInstanceKHR[]` (world transform)
    u32 prim_count{0u}; ///< +0x08: Triangle count (`index_count / 3`)
    u32 flags{0u};      ///< +0x0c: Bit 0 = two-sided (`CullNone`)
};
static_assert(sizeof(GpuEmissiveMeshJob) == 16u, "GpuEmissiveMeshJob must be exactly 16 bytes");
static_assert(alignof(GpuEmissiveMeshJob) == 16u);

/// 32-byte push constants for `rt_emissive_mesh_extract.comp`.
struct alignas(16) RtEmissiveExtractPush {
    float cam_pos_radius[4]{0.0f, 0.0f, 0.0f, kRtEmissiveExtractRadiusM};
    u32 job_count{0u};
    u32 max_mesh_lights{kMaxRtEmissiveLights - kMaxRtEmissiveFireLights};
    u32 flags{0u}; ///< Bit 0 = has_bindless
    float min_luma{kRtEmissiveMinLuma};
};
static_assert(sizeof(RtEmissiveExtractPush) == 32u);

/// 16-byte push constants for `rt_emissive_build_cdf.comp`.
struct alignas(16) RtEmissiveCdfPush {
    u32 fire_count{0u};
    u32 max_total_lights{kMaxRtEmissiveLights};
    u32 frame_index{0u};
    u32 job_count{0u};
};
static_assert(sizeof(RtEmissiveCdfPush) == 16u);

/// Live telemetry snapshot published for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
struct RtEmissiveStatsSnapshot {
    bool hw_supported{false};
    bool active{false};
    u32 total_lights{0u};
    u32 mesh_tris{0u};
    u32 fire_emitters{0u};
    u32 torch_emitters{0u};
    u32 vfx_emitters{0u};
    u32 btl_lights{0u};
    u32 mesh_jobs{0u};
    u32 overflow_count{0u};
    float total_flux{0.0f};
    float mesh_flux{0.0f};
    float fire_flux{0.0f};
    float max_radiance{0.0f};
    u64 vram_bytes{0u};
    float ms_extract{0.0f};
    float ms_cdf{0.0f};

    [[nodiscard]] float TotalMs() const noexcept {
        return ms_extract + ms_cdf;
    }
};

/// Rec.709 linear luminance helper (matches GLSL `rt_emissive_luma`).
[[nodiscard]] constexpr float RtEmissiveLuminance(float r, float g, float b) noexcept {
    const float rr = (r > 0.0f) ? r : 0.0f;
    const float gg = (g > 0.0f) ? g : 0.0f;
    const float bb = (b > 0.0f) ? b : 0.0f;
    return 0.2126f * rr + 0.7152f * gg + 0.0722f * bb;
}

/// Octahedral 2x16-bit snorm normal packing (exact match with GLSL `packSnorm2x16`).
[[nodiscard]] inline u32 PackOctNormal16(float nx, float ny, float nz) noexcept {
    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (!(len > 1e-12f)) {
        nx = 0.0f;
        ny = 1.0f;
        nz = 0.0f;
    } else {
        nx /= len;
        ny /= len;
        nz /= len;
    }
    const float l1 = std::fabs(nx) + std::fabs(ny) + std::fabs(nz);
    float ox = nx / l1;
    float oy = ny / l1;
    if (nz < 0.0f) {
        const float wx = (1.0f - std::fabs(oy)) * ((ox >= 0.0f) ? 1.0f : -1.0f);
        const float wy = (1.0f - std::fabs(ox)) * ((oy >= 0.0f) ? 1.0f : -1.0f);
        ox = wx;
        oy = wy;
    }
    const auto to_s16 = [](float v) noexcept -> u16 {
        const float c = std::clamp(v, -1.0f, 1.0f);
        const s32 q = static_cast<s32>(std::lrint(c * 32767.0f));
        return static_cast<u16>(static_cast<s16>(std::clamp(q, -32767, 32767)));
    };
    return static_cast<u32>(to_s16(ox)) | (static_cast<u32>(to_s16(oy)) << 16u);
}

inline void UnpackOctNormal16(u32 packed, float out[3]) noexcept {
    const s16 qx = static_cast<s16>(packed & 0xFFFFu);
    const s16 qy = static_cast<s16>((packed >> 16u) & 0xFFFFu);
    float x = std::clamp(static_cast<float>(qx) / 32767.0f, -1.0f, 1.0f);
    float y = std::clamp(static_cast<float>(qy) / 32767.0f, -1.0f, 1.0f);
    const float z = 1.0f - std::fabs(x) - std::fabs(y);
    if (z < 0.0f) {
        const float ox = x;
        const float oy = y;
        x = (1.0f - std::fabs(oy)) * ((ox >= 0.0f) ? 1.0f : -1.0f);
        y = (1.0f - std::fabs(ox)) * ((oy >= 0.0f) ? 1.0f : -1.0f);
    }
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len > 1e-12f) {
        out[0] = x / len;
        out[1] = y / len;
        out[2] = z / len;
    } else {
        out[0] = 0.0f;
        out[1] = 1.0f;
        out[2] = 0.0f;
    }
}

/// Radiant flux `Phi = Luma(Le) * Area * pi * (two_sided ? 2 : 1)` for a diffuse emissive triangle.
[[nodiscard]] constexpr float ComputeTriangleEmissiveFlux(float r, float g, float b, float area,
                                                          bool two_sided) noexcept {
    if (!(area > 0.0f)) {
        return 0.0f;
    }
    return RtEmissiveLuminance(r, g, b) * area * kRtEmissivePi * (two_sided ? 2.0f : 1.0f);
}

/// Radiant flux for a vertical fire plume / torch capsule-sphere emitter of horizontal radius `r`
/// and vertical `half_height` (`Area = 4*pi*r*(r + half_height)`).
[[nodiscard]] constexpr float ComputeSphereEmissiveFlux(float r, float g, float b, float radius,
                                                        float half_height) noexcept {
    if (!(radius > 0.0f)) {
        return 0.0f;
    }
    const float hh = (half_height > 0.0f) ? half_height : 0.0f;
    const float surf_area = 4.0f * kRtEmissivePi * radius * (radius + hh);
    return RtEmissiveLuminance(r, g, b) * surf_area * kRtEmissivePi;
}

/// Builds a normalized inclusive prefix-sum CDF in `[0..1]` (`out_cdf[count - 1] = 1.0f`).
/// Returns `true` if `out_total_flux > 0` and CDF is valid for binary-search sampling.
inline bool BuildNormalizedPrefixCdfCpu(const float* fluxes, u32 count, float* out_cdf,
                                        float& out_total_flux) noexcept {
    out_total_flux = 0.0f;
    if (!fluxes || !out_cdf || count == 0u) {
        return false;
    }
    double sum = 0.0;
    for (u32 i = 0u; i < count; ++i) {
        const double f = (std::isfinite(fluxes[i]) && fluxes[i] > 0.0f) ? fluxes[i] : 0.0;
        sum += f;
        out_cdf[i] = static_cast<float>(sum);
    }
    out_total_flux = static_cast<float>(sum);
    if (!(sum > 1e-12)) {
        const float inv_n = 1.0f / static_cast<float>(count);
        for (u32 i = 0u; i < count; ++i) {
            out_cdf[i] = static_cast<float>(i + 1u) * inv_n;
        }
        out_cdf[count - 1u] = 1.0f;
        return false;
    }
    const double inv = 1.0 / sum;
    for (u32 i = 0u; i < count; ++i) {
        out_cdf[i] = std::clamp(static_cast<float>(static_cast<double>(out_cdf[i]) * inv), 0.0f, 1.0f);
    }
    out_cdf[count - 1u] = 1.0f;
    return true;
}

/// O(log N) binary-search importance sampler over a normalized inclusive prefix-sum CDF.
[[nodiscard]] inline u32 SampleCdfBinarySearchCpu(const float* cdf, u32 count, float u) noexcept {
    if (!cdf || count == 0u) {
        return 0u;
    }
    const float target = std::clamp(u, 0.0f, 0.99999994f);
    u32 lo = 0u;
    u32 hi = count - 1u;
    while (lo < hi) {
        const u32 mid = lo + ((hi - lo) >> 1u);
        if (cdf[mid] < target) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/// Pure-CPU proximity deduplication test between `FireHeatHazeTracker` `FirePlume`/`Torch`
/// emitters and live warm BTL point lights in `Full Direct + Emissive` / Path Tracing mode:
/// prevents double-lighting bonfires (e.g. Forbidden Woods / Central Yharnam) when FromSoftware
/// already placed a live BTL light inside the flame, while NEVER deduplicating `VfxGlow` candles
/// or emissive mesh windows and preserving distant fires that exceed the BTL light budget.
[[nodiscard]] inline bool ShouldDedupEmissiveAgainstBtl(u32 em_kind, const float (&em_pos)[3],
                                                        float btl_x, float btl_y, float btl_z,
                                                        float btl_r, float btl_g, float btl_b,
                                                        bool btl_is_spot) noexcept {
    if (btl_is_spot) {
        return false;
    }
    const float max_r = (em_kind == 1u) ? 1.85f : ((em_kind == 2u) ? 1.15f : 0.0f);
    if (!(max_r > 0.0f)) {
        return false;
    }
    const float peak = std::max({btl_r, btl_g, btl_b});
    if (!(peak > 0.05f) || btl_r < btl_b * 0.90f) {
        return false;
    }
    const float dx = em_pos[0] - btl_x;
    const float dy = em_pos[1] - btl_y;
    const float dz = em_pos[2] - btl_z;
    // Allow slightly more vertical slack (bonfire BTL bulb often floats 0.4-0.9 m above embers).
    const float d2 = dx * dx + (dy * 0.70f) * (dy * 0.70f) + dz * dz;
    return d2 <= (max_r * max_r);
}

} // namespace Vulkan

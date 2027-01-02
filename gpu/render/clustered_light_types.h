// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): GPU Clustered Light Culling (Forward+ 3D Light Grid) — Shared POD Contracts.
//
// Pure C++20 header (no Vulkan dependencies) shared across:
//   - `gpu/render/vk_clustered_lights.{h,cpp}` (`VkClusteredLightPass` compute culler & readback)
//   - `gpu/render/shaders/cluster_light_cull.comp` (exact std430 ABI mirrored with `static_assert`)
//   - `gpu/shim/bbport_guest_hooks.cpp` (CPU-1 unconditional post-shadow capture at VMA `0x22a5ccd`)
//   - `tests/test_clustered_lights.cpp` (standalone unit & Vulkan compute tests)
//
// Sealed Bloodborne local-light contract (verified from `eboot.bin` `0xea0610`, `0xea0b70`,
// `0xea0ce0`, `0xea18a0`, `0x22a5be0..0x22a5d3f`, `0x22b5220..0x22b57db` and native PBR shaders):
//   - Buckets `0x65..0x6d`:
//       0x65: Unshadowed Physical Point (`GXLightAcc_DPointLight1..12`, `ps_370174f7`)
//       0x66: Shadowed Physical Point   (`GXLightAcc_DPointLightShadowed1..4`, `packed+0xa8 != 0`)
//       0x6a: Unshadowed Legacy Point   (`GXLightAcc_LegacyDPointLight1..12`, `ps_7cc2c044`/`9f9ef267`)
//       0x6b: Shadowed Legacy Point     (`GXLightAcc_LegacyDPointLightShadowed1..4`, `packed+0xa8 != 0`)
//       0x67: Unshadowed Physical Spot  (`GXLightAcc_DSpotLight1..4`, `packed[0x179] == 0`, `ps_bae5454e`)
//       0x6c: Unshadowed Legacy Spot    (`GXLightAcc_DSpotLight1..4`, `packed[0x179] == 1`, `ps_bae5454e`)
//       0x68: Shadowed Physical Spot    (`GXLightAcc_DSpotLightShadowed1..4`, `packed+0x170 != 0`)
//       0x6d: Shadowed Legacy Spot      (`GXLightAcc_DSpotLightShadowed1..4`, `packed+0x170 != 0`)
//       0x69: Unshadowed Line/Capsule   (`GXLightAcc_DLineLight1..4`, tracked in audit)
//   - Camera convention (`sub_21aa290`, `GXCullContext + 0x10..0x10f`):
//       Row-vector D3D Left-Handed `+Z` forward (`pos_v = pos_w * View`, `P[2][3] == +1.0f`,
//       `P[0][0] > 0`, `P[1][1] > 0`, Forward-Z `0.0 = near`, `1.0 = far`).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace Vulkan {

enum class ClusteredLightsMode : uint8_t {
    Off = 0,    ///< Completely disabled (0 B VRAM, 0 pipelines, 0.000 ms CPU/GPU).
    Active = 1, ///< Active clustered culling (Phase A Step 2.1: audit-only; Phase B Step 2.2: shading).
    Audit = 2,  ///< Explicit dry-run compute cull + zero-stall readback audit without replacing draws.
};

/// Parses `BB_GPU_CLUSTERED_LIGHTS` (`0` = Off, `1` = Active [default on beta], `2` = Audit).
[[nodiscard]] inline ClusteredLightsMode ParseClusteredLightsModeEnv(
    const char* env_value) noexcept {
    if (!env_value || env_value[0] == '\0') {
        return ClusteredLightsMode::Active;
    }
    char* end = nullptr;
    const long v = std::strtol(env_value, &end, 10);
    if (end == env_value) {
        return ClusteredLightsMode::Active;
    }
    if (v <= 0) {
        return ClusteredLightsMode::Off;
    }
    if (v == 2) {
        return ClusteredLightsMode::Audit;
    }
    return ClusteredLightsMode::Active;
}

/// 3D Frustum Cluster Grid dimensions (`16 x 9 x 24 = 3,456` clusters = `54` workgroups of `64`).
inline constexpr uint32_t kClusterTilesX = 16u;
inline constexpr uint32_t kClusterTilesY = 9u;
inline constexpr uint32_t kClusterSlicesZ = 24u;
inline constexpr uint32_t kTotalClusters = kClusterTilesX * kClusterTilesY * kClusterSlicesZ;
static_assert(kTotalClusters == 3456u);
static_assert((kTotalClusters % 64u) == 0u);

inline constexpr uint32_t kClusterCullWorkgroupSize = 64u;
inline constexpr uint32_t kClusteredLightFramesInFlight = 4u;
/// Packed 2x u16 per uint in `cluster_light_cull.comp` (`uint local_ids_packed[64]`), doubling
/// per-cluster capacity from 64 -> 128 lights at the exact same 256 B/thread VGPR budget and 0 B extra VRAM.
inline constexpr uint32_t kClusterMaxLightsPerCluster = 128u;
inline constexpr uint32_t kClusterMaxSpotLights = 128u;
inline constexpr uint32_t kClusterNoSpotProj = 0xFFu;

/// Default logarithmic cluster far distance in meters; the last slice (`tz == 23`) extends
/// conservatively to `cam_far` so distant lights beyond `256 m` are never clipped.
inline constexpr float kClusterDefaultFarZ = 256.0f;
inline constexpr float kClusterMinNearZ = 0.05f;
inline constexpr float kClusterMaxNearZ = 2.0f;

/// Light classification encoded in `GpuClusteredLight::meta[0]` bits `[0..3]`.
enum class ClusteredLightType : uint32_t {
    PointPhysical = 0u, ///< Bucket `0x65` (unshadowed) / `0x66` (shadowed)
    PointLegacy = 1u,   ///< Bucket `0x6a` (unshadowed) / `0x6b` (shadowed)
    SpotPhysical = 2u,  ///< Bucket `0x67` (unshadowed) / `0x68` (shadowed)
    SpotLegacy = 3u,    ///< Bucket `0x6c` (unshadowed) / `0x6d` (shadowed)
    Line = 4u,          ///< Bucket `0x69` (unshadowed capsule/line, audited)
};

inline constexpr uint32_t kClusterLightTypeMask = 0xFu;
inline constexpr uint32_t kClusterLightFlagShadowed = 1u << 4u;
inline constexpr uint32_t kClusterLightFlagMuted = 1u << 5u;
inline constexpr uint32_t kClusterLightFlagRtShadow = 1u << 6u; ///< Stage 3A: Casts Hardware RT shadow in `VkRtShadowsPass`
inline constexpr uint32_t kClusterLightFlagHandLantern = 1u << 7u; ///< #33: Player waist Hand Lantern (exclude `RT_MASK_PLAYER` in RT/PT shadows)

/// Push-constant flags (`GpuClusterCullPushConstants::flags`).
inline constexpr uint32_t kClusterCullFlagYTopPosNdc = 1u << 0u; ///< Bloodborne D3D: `ty=0` -> `ndc.y=+1`
inline constexpr uint32_t kClusterCullFlagZNegForward = 1u << 1u; ///< `0` for Bloodborne `+Z` forward
inline constexpr uint32_t kClusterCullFlagSkipShadowed = 1u << 2u; ///< Skip `kClusterLightFlagShadowed`
inline constexpr uint32_t kClusterCullFlagWriteStats = 1u << 3u;   ///< Reduce & write `stats_buf` (readback frames only)

/// Push-constant flags (`GpuClusterShadePushConstants::flags`).
inline constexpr uint32_t kClusterShadeFlagYFlip = 1u << 0u;              ///< Active Vulkan viewport has `height < 0`
inline constexpr uint32_t kClusterShadeFlagZNegForward = 1u << 1u;        ///< `0` for Bloodborne `+Z` forward
inline constexpr uint32_t kClusterShadeFlagUseRtLocalShadows = 1u << 2u;  ///< Stage 3A: Composite denoised RT local light diff/spec & skip `kClusterLightFlagRtShadow` lights in loop
inline constexpr uint32_t kClusterShadeFlagRtLocalSplitRight = 1u << 3u;  ///< Stage 3A Split Debug: Left = unshadowed (`vis=1`), Right = RT local shadows

[[nodiscard]] inline uint32_t PackClusterLightMeta0(
    ClusteredLightType type, bool shadowed, bool muted, uint8_t raw_bucket,
    uint8_t spot_proj_idx = static_cast<uint8_t>(kClusterNoSpotProj),
    uint8_t shadow_slot = 0u) noexcept {
    uint32_t m = static_cast<uint32_t>(type) & kClusterLightTypeMask;
    if (shadowed) {
        m |= kClusterLightFlagShadowed;
    }
    if (muted) {
        m |= kClusterLightFlagMuted;
    }
    m |= (static_cast<uint32_t>(raw_bucket) << 8u);
    m |= (static_cast<uint32_t>(spot_proj_idx) << 16u);
    m |= (static_cast<uint32_t>(shadow_slot) << 24u);
    return m;
}

[[nodiscard]] inline uint32_t UnpackClusterLightSpotProjIdx(uint32_t meta0) noexcept {
    return (meta0 >> 16u) & 0xFFu;
}

/// Computes conservative bounding-sphere culling radius for a light in View space.
/// `SpotLegacy` attenuates axially by `pw / r` (`ps_896e7242.frag:96`, `ps_bae5454e_pbr.frag:154`),
/// so cone far-rim points sit at radial distance `r / cos_outer > r` from the apex.
[[nodiscard]] inline float ComputeClusterLightCullRadius(ClusteredLightType type, float radius,
                                                         float cos_outer) noexcept {
    if (type == ClusteredLightType::SpotLegacy && std::isfinite(cos_outer) && cos_outer > 0.0f &&
        cos_outer < 1.0f) {
        return radius / std::max(cos_outer, 0.25f);
    }
    return radius;
}

/// Live A/B gating decision for skipping `ClusteredLights:Cull` completely in `Force Legacy`
/// (`0.000 ms` GPU). Preserves zero-flicker on the single transition frame where CPU 1 already
/// compacted unshadowed lights (`cpu1_compacted == true`), and keeps `Audit` (`=2`) active.
[[nodiscard]] constexpr bool ShouldSkipClusteredLightCullForForceLegacy(
    ClusteredLightsMode mode, bool force_legacy, bool cpu1_compacted) noexcept {
    return (mode == ClusteredLightsMode::Active) && force_legacy && !cpu1_compacted;
}

/// Live A/B gating decision for single-pass clustered unshadowed deferred shading.
/// Guarantees zero-flicker transitions when `Force Legacy` toggles mid-flight (if CPU 1 already
/// compacted this frame's unshadowed lights out of `ptrs_addr`, we still shade this frame via
/// clustered lighting and cleanly return to 100% Legacy on the very next frame).
[[nodiscard]] inline bool IsClusteredLightsShadeEffective(
    ClusteredLightsMode mode, bool force_legacy, bool gpu_ready, bool snap_valid, bool truncated,
    bool recent_overflow, bool cpu1_compacted) noexcept {
    if (mode != ClusteredLightsMode::Active || !gpu_ready || !snap_valid) {
        return false;
    }
    if (cpu1_compacted) {
        return true;
    }
    if (force_legacy || truncated || recent_overflow) {
        return false;
    }
    return true;
}

/// VRAM sizing profile tuned via `Instance::IsTightVramDevice()` (`<= 6.5 GiB` GPU protection).
struct ClusteredLightPoolProfile {
    bool tight_vram{false};
    uint32_t max_lights{1024u};
    uint32_t max_spots{kClusterMaxSpotLights};
    uint32_t max_lights_per_cluster{kClusterMaxLightsPerCluster};
    uint32_t max_cluster_indices{65536u};
    uint32_t ring_slots{kClusteredLightFramesInFlight};
    uint64_t total_ring_bytes{0u};
};

/// 64-byte std430 sidecar holding the exact 4x4 View-to-SpotProj matrix (`packed + 0x50..0x8f`).
/// Keeps `GpuClusteredLight` strictly 96 B for Tier 2 VolFog/RT while giving `SpotPhysical` and
/// `SpotLegacy` 100% bit-exact projection parity with `ps_bae5454e_pbr.frag` / `ps_896e7242.frag`.
struct alignas(16) GpuClusteredSpotProj {
    float row[4][4]{};
};
static_assert(sizeof(GpuClusteredSpotProj) == 64u);
static_assert(alignof(GpuClusteredSpotProj) == 16u);

/// 96-byte std430 GPU light record (6 x `vec4`/`uvec4`), compatible with:
///   - Stage 2 Step 2.2 Single-Pass Clustered Deferred PBR (View-space + full PBR/translucency)
///   - `v1.3.9-beta` Volumetric Froxel Fog & Stage 2 RT Reflections/RTGI (`pos_world_inv_r2`).
struct alignas(16) GpuClusteredLight {
    float pos_view_radius[4]{};     ///< `.xyz` = View-space position, `.w` = radius (meters)
    float pos_world_inv_r2[4]{};    ///< `.xyz` = World-space position, `.w` = `1 / (r * r)`
    float diff_color_spec_exp[4]{}; ///< `.rgb` = diffuse color, `.w` = `spec_power` (`l_exp`)
    float spec_color_rim_scale[4]{};///< `.rgb` = specular color, `.w` = `rim_scale` (`s2[12]`)
    float spot_dir_cos[4]{};        ///< `.xyz` = unit spot axis (View), `.w` = `cos(outer_half)` (`-1` for points)
    uint32_t meta[4]{};             ///< `[0]`=type/flags/bucket/slot, `[1]`=rim_pow_bits, `[2]`=shadow_density_bits, `[3]`=key_lo
};
static_assert(sizeof(GpuClusteredLight) == 96u);
static_assert(alignof(GpuClusteredLight) == 16u);
static_assert(offsetof(GpuClusteredLight, pos_view_radius) == 0u);
static_assert(offsetof(GpuClusteredLight, pos_world_inv_r2) == 16u);
static_assert(offsetof(GpuClusteredLight, diff_color_spec_exp) == 32u);
static_assert(offsetof(GpuClusteredLight, spec_color_rim_scale) == 48u);
static_assert(offsetof(GpuClusteredLight, spot_dir_cos) == 64u);
static_assert(offsetof(GpuClusteredLight, meta) == 80u);

/// 8-byte per-cluster grid entry (`uvec2(offset, count)` in `cluster_light_indices[]`).
struct alignas(8) GpuClusterGridEntry {
    uint32_t offset{0u};
    uint32_t count{0u};
};
static_assert(sizeof(GpuClusterGridEntry) == 8u);

/// 128-byte compute culling readback & overflow diagnostic buffer (std430).
struct alignas(16) GpuClusterCullStats {
    uint32_t total_indices_allocated{0u}; ///< Raw atomic bump cursor (may exceed `max_indices` on overflow)
    uint32_t non_empty_clusters{0u};      ///< Clusters with `count > 0`
    uint32_t max_lights_per_cluster{0u};  ///< Peak lights written to any single cluster
    uint32_t overflow_count{0u};          ///< Light-cluster assignments dropped by `max_indices` or `max_per_cluster`
    uint32_t slice_non_empty[kClusterSlicesZ]{}; ///< Non-empty cluster count per Z slice `[0..23]`
    uint32_t total_indices_written{0u};   ///< Actual valid indices written (`<= max_indices`)
    uint32_t per_cluster_clamped{0u};     ///< Clusters that hit `max_per_cluster` cap
    uint32_t pad[2]{};
};
static_assert(sizeof(GpuClusterCullStats) == 128u);
static_assert(offsetof(GpuClusterCullStats, slice_non_empty) == 16u);
static_assert(offsetof(GpuClusterCullStats, total_indices_written) == 112u);

/// 64-byte push constants for `cluster_light_cull.comp`.
struct alignas(16) GpuClusterCullPushConstants {
    uint32_t tiles_x{kClusterTilesX};
    uint32_t tiles_y{kClusterTilesY};
    uint32_t slices_z{kClusterSlicesZ};
    uint32_t light_count{0u};
    uint32_t max_per_cluster{kClusterMaxLightsPerCluster};
    uint32_t max_indices{65536u};
    uint32_t flags{kClusterCullFlagYTopPosNdc};
    uint32_t reserved0{0u};
    float z_near{0.1f};
    float z_cluster_far{kClusterDefaultFarZ};
    float cam_far{3000.0f};
    float inv_proj_x{1.0f};
    float inv_proj_y{1.0f};
    float log_far_over_near{7.8477625f};
    float pad0{0.0f};
    float pad1{0.0f};
};
static_assert(sizeof(GpuClusterCullPushConstants) == 64u);

/// 48-byte push constants for `clustered_lights_shade.{vert,frag}`.
struct alignas(16) GpuClusterShadePushConstants {
    uint32_t tiles_x{kClusterTilesX};
    uint32_t tiles_y{kClusterTilesY};
    uint32_t slices_z{kClusterSlicesZ};
    uint32_t unsh_light_count{0u};
    uint32_t d0_dword_offset{0u};
    uint32_t flags{0u};
    uint32_t spot_proj_count{0u};
    uint32_t reserved0{0u};
    float z_near{0.1f};
    float inv_log_far_over_near{1.0f / 7.8477625f};
    float jitter_ndc_x{0.0f}; // -2*jx / render_w (un-jitters clip_x for jittered G-Buffer depth)
    float jitter_ndc_y{0.0f}; // +2*jy / render_h (un-jitters D3D clip_y_d3d for jittered depth)
};
static_assert(sizeof(GpuClusterShadePushConstants) == 48u);

[[nodiscard]] inline ClusteredLightPoolProfile ComputeClusteredLightPoolProfile(
    bool tight_vram) noexcept {
    ClusteredLightPoolProfile p{};
    p.tight_vram = tight_vram;
    p.max_lights = tight_vram ? 512u : 1024u;
    p.max_spots = kClusterMaxSpotLights;
    // B4-1 Direct Fixed-Stride Packed u16 layout: each cluster owns `(max_lights_per_cluster / 2)`
    // u32 words (2x u16 light indices/word), eliminating per-thread local array spills, 12-barrier
    // WG prefix sum, global atomicAdd contention, and global buffer overflow completely.
    // Keep 128 lights/cluster on compact <=6.5 GiB profiles too (+1.7 MiB total across 4 ring slots):
    // capping at 64 overflowed dense Central Yharnam clusters (`ovf>10k`, triggering legacy fallbacks
    // and GPU->CPU readbacks on handhelds/4-6 GB GPUs, refs Issue #89).
    p.max_lights_per_cluster = kClusterMaxLightsPerCluster;
    p.max_cluster_indices = kTotalClusters * (p.max_lights_per_cluster >> 1u);
    p.ring_slots = kClusteredLightFramesInFlight;
    const uint64_t per_slot =
        static_cast<uint64_t>(p.max_lights) * sizeof(GpuClusteredLight) +
        static_cast<uint64_t>(p.max_spots) * sizeof(GpuClusteredSpotProj) +
        static_cast<uint64_t>(kTotalClusters) * sizeof(GpuClusterGridEntry) +
        static_cast<uint64_t>(p.max_cluster_indices) * sizeof(uint32_t) +
        2u * sizeof(GpuClusterCullStats);
    p.total_ring_bytes = per_slot * p.ring_slots;
    return p;
}

/// Computes sanitized `(z_near, z_cluster_far, cam_far, log_far_over_near)` from raw camera planes.
struct ClusterDepthParams {
    float z_near{0.1f};
    float z_cluster_far{kClusterDefaultFarZ};
    float cam_far{3000.0f};
    float log_far_over_near{7.8477625f};
};

[[nodiscard]] inline ClusterDepthParams ComputeClusterDepthParams(float raw_near,
                                                                  float raw_far) noexcept {
    ClusterDepthParams out{};
    const float safe_near = (std::isfinite(raw_near) && raw_near > 1e-4f) ? raw_near : 0.1f;
    const float safe_far = (std::isfinite(raw_far) && raw_far > safe_near * 2.0f) ? raw_far : 3000.0f;
    out.z_near = std::clamp(safe_near, kClusterMinNearZ, kClusterMaxNearZ);
    out.cam_far = std::max(safe_far, out.z_near * 4.0f);
    out.z_cluster_far = std::clamp(std::min(out.cam_far, kClusterDefaultFarZ),
                                   out.z_near * 2.0f, 3000.0f);
    out.log_far_over_near = std::log(out.z_cluster_far / out.z_near);
    return out;
}

/// Logarithmic Z-slice `[z0, z1]` matching `cluster_light_cull.comp` 1:1.
inline void ComputeClusterSliceBounds(uint32_t tz, uint32_t slices_z,
                                      const ClusterDepthParams& dp,
                                      float& out_z0, float& out_z1) noexcept {
    const float inv_sz = 1.0f / static_cast<float>(slices_z);
    out_z0 = dp.z_near * std::exp(dp.log_far_over_near * (static_cast<float>(tz) * inv_sz));
    if (tz + 1u >= slices_z) {
        out_z1 = std::max(dp.cam_far, dp.z_cluster_far);
    } else {
        out_z1 = dp.z_near * std::exp(dp.log_far_over_near * (static_cast<float>(tz + 1u) * inv_sz));
    }
}

/// Inverse logarithmic Z-slice lookup for fragment shaders & unit tests (`[0, slices_z - 1]`).
[[nodiscard]] inline uint32_t ComputeClusterSliceFromDepth(float view_z, uint32_t slices_z,
                                                           const ClusterDepthParams& dp) noexcept {
    if (!(view_z > dp.z_near) || !(dp.log_far_over_near > 0.0f)) {
        return 0u;
    }
    const float t = std::log(view_z / dp.z_near) / dp.log_far_over_near;
    if (t <= 0.0f) {
        return 0u;
    }
    const float scaled = std::floor(t * static_cast<float>(slices_z));
    if (scaled >= static_cast<float>(slices_z)) {
        return slices_z - 1u;
    }
    return static_cast<uint32_t>(scaled);
}

struct ClusterViewAabb {
    std::array<float, 3> min{};
    std::array<float, 3> max{};
};

/// Exact conservative View-Space AABB enclosing cluster `(tx, ty, tz)` (`+Z` forward).
[[nodiscard]] inline ClusterViewAabb ComputeClusterViewAabb(
    uint32_t tx, uint32_t ty, uint32_t tz, uint32_t tiles_x, uint32_t tiles_y, uint32_t slices_z,
    const ClusterDepthParams& dp, float inv_proj_x, float inv_proj_y,
    bool y_top_pos_ndc = true) noexcept {
    float z0 = 0.0f;
    float z1 = 0.0f;
    ComputeClusterSliceBounds(tz, slices_z, dp, z0, z1);

    const float u0 = static_cast<float>(tx) / static_cast<float>(tiles_x);
    const float u1 = static_cast<float>(tx + 1u) / static_cast<float>(tiles_x);
    const float v0 = static_cast<float>(ty) / static_cast<float>(tiles_y);
    const float v1 = static_cast<float>(ty + 1u) / static_cast<float>(tiles_y);

    const float nx0 = 2.0f * u0 - 1.0f;
    const float nx1 = 2.0f * u1 - 1.0f;
    const float ny_a = y_top_pos_ndc ? (1.0f - 2.0f * v0) : (2.0f * v0 - 1.0f);
    const float ny_b = y_top_pos_ndc ? (1.0f - 2.0f * v1) : (2.0f * v1 - 1.0f);
    const float ny0 = std::min(ny_a, ny_b);
    const float ny1 = std::max(ny_a, ny_b);

    const float x00 = nx0 * z0 * inv_proj_x;
    const float x01 = nx1 * z0 * inv_proj_x;
    const float x10 = nx0 * z1 * inv_proj_x;
    const float x11 = nx1 * z1 * inv_proj_x;

    const float y00 = ny0 * z0 * inv_proj_y;
    const float y01 = ny1 * z0 * inv_proj_y;
    const float y10 = ny0 * z1 * inv_proj_y;
    const float y11 = ny1 * z1 * inv_proj_y;

    ClusterViewAabb box{};
    box.min[0] = std::min({x00, x01, x10, x11});
    box.max[0] = std::max({x00, x01, x10, x11});
    box.min[1] = std::min({y00, y01, y10, y11});
    box.max[1] = std::max({y00, y01, y10, y11});
    box.min[2] = z0;
    box.max[2] = z1;
    return box;
}

/// Exact sphere-vs-AABB intersection test (matching `cluster_light_cull.comp`).
[[nodiscard]] inline bool TestSphereVsClusterAabb(const std::array<float, 3>& center, float radius,
                                                  const ClusterViewAabb& box) noexcept {
    if (!(radius > 0.0f) || !std::isfinite(radius)) {
        return false;
    }
    const float cx = std::clamp(center[0], box.min[0], box.max[0]);
    const float cy = std::clamp(center[1], box.min[1], box.max[1]);
    const float cz = std::clamp(center[2], box.min[2], box.max[2]);
    const float dx = center[0] - cx;
    const float dy = center[1] - cy;
    const float dz = center[2] - cz;
    return (dx * dx + dy * dy + dz * dz) <= (radius * radius);
}

/// Conservative cone-vs-cluster-bounding-sphere test (zero false negatives; accepts obtuse cones).
[[nodiscard]] inline bool TestSpotConeVsClusterAabb(const std::array<float, 3>& apex,
                                                    const std::array<float, 3>& unit_dir,
                                                    float range, float cos_outer,
                                                    const ClusterViewAabb& box) noexcept {
    if (!(cos_outer > 0.0f) || cos_outer >= 1.0f || !std::isfinite(cos_outer)) {
        // Obtuse (>= 90 deg half-angle) or degenerate cone: rely conservatively on sphere-AABB test.
        return true;
    }
    const float hx = 0.5f * (box.max[0] - box.min[0]);
    const float hy = 0.5f * (box.max[1] - box.min[1]);
    const float hz = 0.5f * (box.max[2] - box.min[2]);
    const float sphere_r = std::sqrt(hx * hx + hy * hy + hz * hz);

    const float vx = 0.5f * (box.min[0] + box.max[0]) - apex[0];
    const float vy = 0.5f * (box.min[1] + box.max[1]) - apex[1];
    const float vz = 0.5f * (box.min[2] + box.max[2]) - apex[2];

    const float v_len_sq = vx * vx + vy * vy + vz * vz;
    const float v1_len = vx * unit_dir[0] + vy * unit_dir[1] + vz * unit_dir[2];

    if (v1_len < -sphere_r) {
        return false;
    }
    if (v1_len > range + sphere_r) {
        return false;
    }
    const float sin_outer = std::sqrt(std::max(0.0f, 1.0f - cos_outer * cos_outer));
    const float v2_len = std::sqrt(std::max(0.0f, v_len_sq - v1_len * v1_len));
    const float dist_to_cone = v2_len * cos_outer - v1_len * sin_outer;
    return dist_to_cone <= sphere_r;
}

/// Extracts conservative unit spot axis and `cos(outer_half_angle)` from `GXPackedSpotLight`
/// View-to-Projection matrix rows (`packed + 0x50..+0x8f`, verified in `ps_bae5454e_pbr.frag:85-90`).
inline void ExtractSpotConeFromProjRows(const float row0[4], const float row1[4],
                                        const float row3[4], float out_dir_cos[4]) noexcept {
    const float len3 = std::sqrt(row3[0] * row3[0] + row3[1] * row3[1] + row3[2] * row3[2]);
    const float len0 = std::sqrt(row0[0] * row0[0] + row0[1] * row0[1] + row0[2] * row0[2]);
    const float len1 = std::sqrt(row1[0] * row1[0] + row1[1] * row1[1] + row1[2] * row1[2]);
    if (!(len3 > 1e-5f) || !(len0 > 1e-5f) || !(len1 > 1e-5f) ||
        !std::isfinite(len3) || !std::isfinite(len0) || !std::isfinite(len1)) {
        out_dir_cos[0] = 0.0f;
        out_dir_cos[1] = 0.0f;
        out_dir_cos[2] = 1.0f;
        out_dir_cos[3] = -1.0f;
        return;
    }
    const float inv_len3 = 1.0f / len3;
    out_dir_cos[0] = row3[0] * inv_len3;
    out_dir_cos[1] = row3[1] * inv_len3;
    out_dir_cos[2] = row3[2] * inv_len3;
    const float tan_outer = std::max(len3 / len0, len3 / len1);
    const float cos_outer = 1.0f / std::sqrt(1.0f + tan_outer * tan_outer);
    out_dir_cos[3] = std::isfinite(cos_outer) ? std::clamp(cos_outer, 0.0f, 0.9999f) : -1.0f;
}

/// Per-call CPU-1 double-push guard between `0x22a5ccd` (main capture) and `0x22a6037` (empty
/// merge). When CPU-1 compacts `count -> 0` inside `0x22a5ccd`, `0x22a5d6f` jumps directly to
/// `0x22a6037` on the same `rbp` frame; this helper suppresses the redundant empty push and resets
/// `captured_rbp` so the next `sub_22a0a30` call starts clean.
[[nodiscard]] inline bool ShouldSuppressEmptyClusteredCapture(uint64_t& captured_rbp,
                                                              uint64_t cur_rbp) noexcept {
    if (captured_rbp != 0u && captured_rbp == cur_rbp) {
        captured_rbp = 0u;
        return true;
    }
    return false;
}

/// Classifies Bloodborne's ScreenSpaceAO2 / bilateral-AO pixel shaders whose RT0 output carries
/// `g_SSAOTexture` (`slot=33`, AO in `.x`) for `VkClusteredLightPass::ExecuteShade`:
///   - `HalfRes`: half-res `R8G8B8A8Unorm` `[r13+0x68]` written by `ScreenSpaceAO2_*` / bilateral
///     blur (fed directly to deferred lighting in `AO = Default` on heavy maps with `ssao[0x1b8]==0`
///     such as Central Yharnam `m24_01`, where `ps_c45c51cb` does not run).
///   - `FullRes`: full-res `R8Unorm` `[r13+0xc0]` written by `ScreenSpaceAO2_BilateralUpScale`
///     (`ps_c45c51cb`, or replaced in-place by `NativeAo` in XeGTAO/VBAO) or `CombineAO*`; when it
///     runs later in the same frame it supersedes any earlier `HalfRes` capture.
enum class ClusteredSsaoSourceKind : uint8_t {
    None = 0,
    HalfRes = 1,
    FullRes = 2,
};

[[nodiscard]] constexpr ClusteredSsaoSourceKind ClassifyClusteredSsaoSourcePs(
    uint64_t ps_hash) noexcept {
    switch (ps_hash) {
    case 0x00000000c45c51cbULL: // ScreenSpaceAO2_BilateralUpScale (full-res & NativeAo in-place)
    case 0x00000000114b2257ULL: // CombineAO3Texture
    case 0x000000007efecca6ULL: // CombineAOTexture
    case 0x00000000b5f8c858ULL: // ScreenSpaceAOAndCombine
        return ClusteredSsaoSourceKind::FullRes;
    case 0x00000000cbbca5dcULL: // ScreenSpaceAO2_WithNormal (half-res [r13+0x68])
    case 0x0000000083da8467ULL: // ScreenSpaceAO2_WithNormalReProj (half-res [r13+0x68])
    case 0x000000007b1a6a02ULL: // ScreenSpaceAO2 (half-res)
    case 0x0000000063bf8617ULL: // ScreenSpaceAO2_ReProj (half-res)
    case 0x000000005196090eULL: // BilateralBlurAO4 (half-res)
    case 0x00000000a707b215ULL: // BilateralBlurAOWithDepthNormal (half-res)
        return ClusteredSsaoSourceKind::HalfRes;
    default:
        return ClusteredSsaoSourceKind::None;
    }
}

/// Fixed power-of-two `seq`-indexed ring buffer for exact CPU-1 -> CPU-3 frame handoff (`0` lag).
/// Unlike a blind `pop_front()` FIFO, CPU 1 running ahead or skipping menu/loading frames never
/// shifts clustered lighting behind CPU 3's active camera.
template <typename SnapshotT, std::size_t Capacity = 16u>
class ClusteredLightSeqRing {
    static_assert((Capacity & (Capacity - 1u)) == 0u && Capacity >= 4u,
                  "Capacity must be a power of two >= 4");

public:
    enum class FetchResult : uint8_t {
        ExactSeq = 0,
        MissFallbackLatest = 1,
        LatestUnbound = 2,
        Empty = 3,
    };

    uint64_t Publish(SnapshotT&& snap) {
        const uint64_t seq = ++next_seq_;
        snap.seq = seq;
        auto& dst = slots_[seq & (Capacity - 1u)];
        if (dst.seq != 0u && dst.seq > last_consumed_seq_) {
            ++overwrites_;
        }
        dst = std::move(snap);
        latest_seq_ = seq;
        return seq;
    }

    FetchResult FetchBySeq(uint64_t target_seq, SnapshotT& out) {
        if (latest_seq_ == 0u) {
            return FetchResult::Empty;
        }
        if (target_seq != 0u) {
            const auto& slot = slots_[target_seq & (Capacity - 1u)];
            if (slot.seq == target_seq) {
                out = slot;
                if (target_seq > last_consumed_seq_) {
                    last_consumed_seq_ = target_seq;
                }
                return FetchResult::ExactSeq;
            }
            const auto& latest = slots_[latest_seq_ & (Capacity - 1u)];
            if (latest.seq == latest_seq_) {
                out = latest;
                if (latest_seq_ > last_consumed_seq_) {
                    last_consumed_seq_ = latest_seq_;
                }
                return FetchResult::MissFallbackLatest;
            }
            return FetchResult::Empty;
        }
        const auto& latest = slots_[latest_seq_ & (Capacity - 1u)];
        if (latest.seq == latest_seq_) {
            out = latest;
            if (latest_seq_ > last_consumed_seq_) {
                last_consumed_seq_ = latest_seq_;
            }
            return FetchResult::LatestUnbound;
        }
        return FetchResult::Empty;
    }

    void Clear() {
        for (auto& s : slots_) {
            s = SnapshotT{};
        }
        latest_seq_ = 0u;
        last_consumed_seq_ = 0u;
        overwrites_ = 0u;
    }

    [[nodiscard]] uint64_t Overwrites() const noexcept {
        return overwrites_;
    }

    [[nodiscard]] uint64_t LatestSeq() const noexcept {
        return latest_seq_;
    }

private:
    std::array<SnapshotT, Capacity> slots_{};
    uint64_t next_seq_{0u};
    uint64_t latest_seq_{0u};
    uint64_t last_consumed_seq_{0u};
    uint64_t overwrites_{0u};
};

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3A (v1.3.9-beta): World-Space Multi-Scale Radiance Hash Grid Contracts & Pure CPU
// Helpers (zero Vulkan headers — 100% standalone unit-testable).
//
// Shared across:
//   - `VkRtRadianceHashGrid` (`vk_rt_hash_grid.{h,cpp}`): 3-tier camera-distance adaptive
//     world-space radiance cache (`0.30 m / 1.00 m / 3.50 m` world-locked voxels, 4x4 octahedral
//     normal quantization, 262,144 slots = 9.00 MiB DeviceLocal VRAM, 0 B when Off).
//   - `rt_hash_grid_{common.glsl,inject_screen.comp,resolve.comp}` & `rt_bvh_debug.comp` Mode 7.
//   - Upcoming PT-3B `VkPathTracerPass` (multi-bounce 2nd+ bounce lookup & 360-deg hit injection).
//   - `tests/test_rt_hash_grid.cpp` (pure-CPU ABI + hash uniformity + SPIR-V + live VVL test).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "common/types.h"

namespace Vulkan {

/// Power-of-two open-addressed hash table capacity (`2^18 = 262,144` slots -> 9.00 MiB total VRAM,
/// fitting cleanly inside RTX 4090 / 4070 / RX 7800 XT L2 caches).
inline constexpr u32 kRtHashGridCapacity = 1u << 18u;
inline constexpr u32 kRtHashGridCapacityMask = kRtHashGridCapacity - 1u;
inline constexpr u32 kRtHashGridMaxProbes = 8u;

/// Fixed-point accumulation scale for lock-free uint32 atomic RGB radiance summing.
/// Each inserted sample is clamped `<= 32.0`, so up to `131,072` samples/slot/frame fit in u32.
inline constexpr float kRtHashGridFixedScale = 1024.0f;
inline constexpr float kRtHashGridMaxSampleRad = 32.0f;

/// World-locked 3-tier cell sizes (meters) & distance switch thresholds from camera.
inline constexpr float kRtHashGridTier0CellM = 0.30f;
inline constexpr float kRtHashGridTier1CellM = 1.00f;
inline constexpr float kRtHashGridTier2CellM = 3.50f;
inline constexpr float kRtHashGridTier0MaxDistM = 10.0f;
inline constexpr float kRtHashGridTier1MaxDistM = 32.0f;

/// Temporal EMA convergence & age-based stale-cell eviction defaults.
inline constexpr u32 kRtHashGridMaxEmaSamples = 16u;
inline constexpr u32 kRtHashGridMaxAgeFrames = 48u;

/// Hard VRAM cap budget for PT-3A Radiance Hash Grid (`<= 16 MiB`; `0 B` when Off).
inline constexpr u64 kRtHashGridVramBudgetBytes = 16ull * 1024ull * 1024ull;

/// `RtHashGridUbo::dims_ctrl[3]` bitfield.
inline constexpr u32 kRtHashGridFlagHasMatTex = 1u << 0u;
inline constexpr u32 kRtHashGridFlagClearAll  = 1u << 1u;

/// 128-byte std140 UBO shared by `rt_hash_grid_inject_screen.comp` & `rt_hash_grid_resolve.comp`.
struct alignas(16) RtHashGridUbo {
    float inv_view_row0[4]{};    ///< +0x00: view-to-world row 0 (w = cam_x)
    float inv_view_row1[4]{};    ///< +0x10: view-to-world row 1 (w = cam_y)
    float inv_view_row2[4]{};    ///< +0x20: view-to-world row 2 (w = cam_z)
    float cur_proj[4]{};         ///< +0x30: x_scale, y_scale (+Y down), proj_z, proj_w
    float jitter_inv_dims[4]{};  ///< +0x40: xy = cur_jitter_uv, zw = 1/inj_w, 1/inj_h
    u32 dims_ctrl[4]{};          ///< +0x50: inj_w, inj_h, frame_idx, flags
    float cam_pos_max_dist[4]{}; ///< +0x60: xyz = cam_ws, w = max_dist_m
    u32 grid_params[4]{};        ///< +0x70: max_ema, max_age, capacity_mask, pad
};
static_assert(sizeof(RtHashGridUbo) == 128u, "RtHashGridUbo must be exactly 128 bytes");
static_assert(alignof(RtHashGridUbo) == 16u);
static_assert(offsetof(RtHashGridUbo, cur_proj) == 0x30u);
static_assert(offsetof(RtHashGridUbo, dims_ctrl) == 0x50u);
static_assert(offsetof(RtHashGridUbo, grid_params) == 0x70u);

/// 32-byte GPU readback counters written by `rt_hash_grid_inject_screen` & `rt_hash_grid_resolve`.
struct RtHashGridGpuCounters {
    u32 active_cells{0u};
    u32 updated_cells{0u};
    u32 evicted_cells{0u};
    u32 inserted_samples{0u};
    u32 dropped_collisions{0u};
    u32 pad[3]{};
};
static_assert(sizeof(RtHashGridGpuCounters) == 32u);

/// Live telemetry snapshot published for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
struct RtHashGridStatsSnapshot {
    bool hw_supported{false};
    bool active{false};
    u32 active_cells{0u};
    u32 updated_cells{0u};
    u32 evicted_cells{0u};
    u32 inserted_samples{0u};
    u32 dropped_collisions{0u};
    u32 capacity{kRtHashGridCapacity};
    u64 vram_bytes{0u};
    float ms_inject{0.0f};
    float ms_resolve{0.0f};

    [[nodiscard]] float TotalMs() const noexcept { return ms_inject + ms_resolve; }

    [[nodiscard]] float OccupancyPct() const noexcept {
        return (capacity > 0u)
                   ? (100.0f * static_cast<float>(active_cells) / static_cast<float>(capacity))
                   : 0.0f;
    }
};

/// Computes exact DeviceLocal SSBO footprint for `VkRtRadianceHashGrid`:
///   - `keys_buf`     (`uint32_t[262144]` = 1.00 MiB)
///   - `accum_buf`    (`uvec4[262144]`    = 4.00 MiB)
///   - `resolved_buf` (`uvec4[262144]`    = 4.00 MiB)
///   Total = 9.00 MiB (`0 B` when inactive).
[[nodiscard]] constexpr u64 ComputeRtHashGridVramBytes(
    u32 capacity = kRtHashGridCapacity) noexcept {
    return static_cast<u64>(capacity) * (4ull + 16ull + 16ull);
}

static_assert(ComputeRtHashGridVramBytes() == 9ull * 1024ull * 1024ull,
              "Default 2^18 Radiance Hash Grid must be exactly 9.00 MiB");
static_assert(ComputeRtHashGridVramBytes() <= kRtHashGridVramBudgetBytes,
              "PT-3A Radiance Hash Grid VRAM footprint must stay within 16 MiB budget");

/// Parses `BB_RT_HASH_GRID` env override (`0`/`off` -> 0, `1`/`on` -> 1, unset -> -1).
[[nodiscard]] inline int ParseRtHashGridEnvOverride(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0) {
        return 0;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "on") == 0 ||
        std::strcmp(raw, "ON") == 0) {
        return 1;
    }
    return -1;
}

/// Pure CPU bit-exact reference matching `rt_hash_grid_common.glsl::hg_pcg_mix`.
[[nodiscard]] constexpr u32 HashGridPcgMix(u32 v) noexcept {
    const u32 state = v * 747796405u + 2891336453u;
    const u32 word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

/// Selects adaptive distance tier (`0 = 0.30 m`, `1 = 1.00 m`, `2 = 3.50 m`).
[[nodiscard]] inline u32 HashGridSelectTier(float cam_dist_m) noexcept {
    if (cam_dist_m < kRtHashGridTier0MaxDistM) {
        return 0u;
    }
    if (cam_dist_m < kRtHashGridTier1MaxDistM) {
        return 1u;
    }
    return 2u;
}

[[nodiscard]] constexpr float HashGridTierCellSize(u32 tier) noexcept {
    return (tier == 0u) ? kRtHashGridTier0CellM
                        : ((tier == 1u) ? kRtHashGridTier1CellM : kRtHashGridTier2CellM);
}

/// Quantizes unit world normal into 6 dominant cube faces `[0..5]` (`±X, ±Y, ±Z`).
/// Strictly separates opposite sides of thin walls/floors (0 light bleed) while eliminating
/// octahedral south-pole seam misses between `R8Unorm` G-Buffer normals and exact TLAS normals!
[[nodiscard]] inline u32 HashGridPackNormalBin(float nx, float ny, float nz) noexcept {
    const float ax = std::fabs(nx);
    const float ay = std::fabs(ny);
    const float az = std::fabs(nz);
    if (ax >= ay && ax >= az) {
        return (nx >= 0.0f) ? 0u : 1u;
    }
    if (ay >= ax && ay >= az) {
        return (ny >= 0.0f) ? 2u : 3u;
    }
    return (nz >= 0.0f) ? 4u : 5u;
}

/// Computes primary bucket index `[0..cap_mask]` and non-zero 32-bit verification checksum
/// (`18 + 32 = 50` bits total entropy -> collision probability `< 1e-10`).
inline void HashGridComputeBucketAndKey(s32 cx, s32 cy, s32 cz, u32 nbin, u32 tier, u32 cap_mask,
                                        u32& out_bucket, u32& out_key32) noexcept {
    const u32 ux = static_cast<u32>(cx);
    const u32 uy = static_cast<u32>(cy);
    const u32 uz = static_cast<u32>(cz);
    const u32 meta = (tier & 3u) | ((nbin & 15u) << 2u);

    u32 h0 = HashGridPcgMix(ux ^ HashGridPcgMix(uy ^ HashGridPcgMix(uz ^ (meta * 0x9E3779B9u))));
    u32 h1 = HashGridPcgMix(
        (ux * 0x85EBCA6Bu) ^ (uy * 0xC2B2AE35u) ^ (uz * 0x27D4EB2Fu) ^ (meta * 0x165667B1u));
    out_bucket = h0 & cap_mask;
    out_key32 = (h1 == 0u) ? 1u : h1;
}

} // namespace Vulkan

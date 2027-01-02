// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2C (v1.3.9-beta): Spatiotemporal ReSTIR Direct Illumination (ReSTIR DI) Contracts &
// Pure CPU Helpers (zero Vulkan headers — 100% standalone unit-testable).
//
// Shared across:
//   - `VkRtRestirDiPass` (`vk_rt_restir_di.{h,cpp}`): half-res Spatiotemporal ReSTIR DI over
//     `VkRtEmissivePool` (stained glass, Yharnam windows, candles, headstones, fires, torches)
//     and live `VkClusteredLightPass` BTL Point/Spot lights, followed by 2-pass joint-bilateral
//     A-Trous denoising and full-res demodulated PBR additive composite onto linear HDR.
//   - `rt_restir_di_{common.glsl,initial.comp,spatial.comp,atrous.comp,composite.frag}`
//     (exact std430 / std140 / push-constant ABI, strictly 0 `OpImageFetch`, `constant_id=7` OMM).
//   - `bbport_settings.h`, `bb_overlay_settings.cpp`, `bb_overlay_telemetry_hud.cpp`.
//   - `tests/test_rt_restir_di.cpp` (pure-CPU ABI + SPIR-V validation + live Vulkan VVL test).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "common/types.h"

namespace Vulkan {

/// Developer / Path-Tracing ReSTIR DI operating mode (`0 = Off` -> strictly `0.00 ms` & `0 B` VRAM).
enum class RtRestirDiMode : u8 {
    Off = 0u,              ///< Disabled (`0.00 ms`, `0 B` VRAM)
    EmissiveOnly = 1u,     ///< Shadowed direct lighting from `VkRtEmissivePool` added onto scene HDR
    FullDirectEmissive = 2u, ///< Unified ReSTIR DI over `BTL Point/Spot + EmissivePool` (replaces raster local lights)
};

/// Developer Debug view for PT-2C ReSTIR DI (`Insert -> Developer Debug`).
enum class RtRestirDiDebugMode : u8 {
    Final = 0u,          ///< Normal composite
    Split = 1u,          ///< Split screen: Left = Vanilla | Right = ReSTIR DI (2px gold divider)
    IrradianceOnly = 2u, ///< X-Ray view: isolated denoised ReSTIR DI direct radiance
};

// `GpuRestirDiReservoir::w1[3]` (`meta`) bit layout:
//   [7:0]   M (sample count, clamped <= 255)
//   [15:8]  flags (see `kRestirDiSampleFlag*`)
//   [23:16] r_core_u8 (emitter core radius in 1 cm steps: 0.01..2.55 m)
//   [31:24] spec_u8 (specular gain: 0..3.98 in 1/64 steps)
inline constexpr u32 kRestirDiSampleFlagValid     = 1u << 0u;
inline constexpr u32 kRestirDiSampleFlagIsBtl     = 1u << 1u;
inline constexpr u32 kRestirDiSampleFlagIsOmni    = 1u << 2u;
inline constexpr u32 kRestirDiSampleFlagTwoSided  = 1u << 3u;
inline constexpr u32 kRestirDiSampleFlagBtlLegacy = 1u << 4u;
inline constexpr u32 kRestirDiSampleFlagMeshTri   = 1u << 5u;

// `RtRestirDiUbo::flags` bitfield.
inline constexpr u32 kRestirDiUboFlagHasBindless      = 1u << 0u;
inline constexpr u32 kRestirDiUboFlagHasEmissive      = 1u << 1u;
inline constexpr u32 kRestirDiUboFlagHasBtlClustered  = 1u << 2u;
inline constexpr u32 kRestirDiUboFlagFullDirectMode   = 1u << 3u;
inline constexpr u32 kRestirDiUboFlagHistValid        = 1u << 4u;
inline constexpr u32 kRestirDiUboFlagZNegForward      = 1u << 5u;
inline constexpr u32 kRestirDiUboFlagHasSpotProjs     = 1u << 6u;
inline constexpr u32 kRestirDiUboFlagSkipRayQuery     = 1u << 7u;
inline constexpr u32 kRestirDiUboFlagSkipTemporal     = 1u << 8u;
inline constexpr u32 kRestirDiUboFlagSkipSpatial      = 1u << 9u;
inline constexpr u32 kRestirDiUboFlagSkipAtrous       = 1u << 10u;
inline constexpr u32 kRestirDiUboFlagHasObjMotion     = 1u << 11u;

// `RtRestirDiCompPush::flags` bitfield.
inline constexpr u32 kRestirDiCompFlagSplitRight    = 1u << 0u;
inline constexpr u32 kRestirDiCompFlagDebugOnly     = 1u << 1u;
inline constexpr u32 kRestirDiCompFlagDebugHasDepth = 1u << 2u;

/// Hard VRAM cap budget for PT-2C ReSTIR DI at 2560x1440 (`<= 112 MiB`; `0 B` when Off).
inline constexpr u64 kRtRestirDiVramBudget1440pBytes = 112ull * 1024ull * 1024ull;

/// Compact 32-byte (`2 x uvec4`) self-contained world-space ReSTIR DI reservoir.
/// Storing exact world position + emission + normal directly inside the reservoir makes
/// temporal & spatial reuse 100% immune to frame-to-frame atomic triangle/BTL index shuffling
/// while fitting two reservoirs per 64 B GPU L1 cache line.
struct alignas(16) GpuRestirDiReservoir {
    u32 w0[4]{0u, 0u, 0u, 0u}; ///< xyz = floatBitsToUint(sample_pos_ws), w = packHalf2x16(em.rg)
    u32 w1[4]{0u, 0u, 0u, 0u}; ///< x = packHalf2x16(em.b, radius_m), y = floatBitsToUint(W), z = oct16_nrm, w = meta
};
static_assert(sizeof(GpuRestirDiReservoir) == 32u, "GpuRestirDiReservoir must be 32 bytes");
static_assert(alignof(GpuRestirDiReservoir) == 16u, "GpuRestirDiReservoir must be 16-byte aligned");

/// 288-byte std140 UBO shared by `rt_restir_di_{initial,spatial,atrous}.comp`.
struct alignas(16) RtRestirDiUbo {
    float cur_inv_view_row0[4]{};  ///< +0x000
    float cur_inv_view_row1[4]{};  ///< +0x010
    float cur_inv_view_row2[4]{};  ///< +0x020
    float cur_view_row0[4]{};      ///< +0x030
    float cur_view_row1[4]{};      ///< +0x040
    float cur_view_row2[4]{};      ///< +0x050
    float reproject_row0[4]{};     ///< +0x060: prev_view * cur_inv_view row 0
    float reproject_row1[4]{};     ///< +0x070
    float reproject_row2[4]{};     ///< +0x080
    float cur_proj[4]{};           ///< +0x090: x_scale, y_scale (+Y down), proj_z, proj_w
    float prev_proj[4]{};          ///< +0x0a0: prev x_scale, y_scale (+Y down), proj_z, proj_w
    float jitter_params[4]{};      ///< +0x0b0: xy = cur_jitter_uv, zw = prev_jitter_uv
    float inv_dims[4]{};           ///< +0x0c0: x=1/half_w, y=1/half_h, z=1/full_w, w=1/full_h
    u32 dims[4]{};                 ///< +0x0d0: half_w, half_h, full_w, full_h
    u32 ctrl0[4]{};                ///< +0x0e0: flags, frame_idx, m_candidates, max_history_m
    u32 cluster_params[4]{};       ///< +0x0f0: tiles_x, tiles_y, slices_z, btl_light_count
    float cluster_depth[4]{};      ///< +0x100: z_near, inv_log_far_over_near, spot_proj_count_f, spatial_radius
    float tunings[4]{};            ///< +0x110: emissive_gain, btl_gain, max_dist_m, firefly_clamp
    float player_lantern_pos[4]{}; ///< +0x120: xyz = player waist Hand Lantern world pos, w = 1.0 if active (#33)
};
static_assert(sizeof(RtRestirDiUbo) == 304u, "RtRestirDiUbo must be exactly 304 bytes");
static_assert(alignof(RtRestirDiUbo) == 16u);
static_assert(offsetof(RtRestirDiUbo, cur_proj) == 0x90u);
static_assert(offsetof(RtRestirDiUbo, dims) == 0xd0u);
static_assert(offsetof(RtRestirDiUbo, tunings) == 0x110u);
static_assert(offsetof(RtRestirDiUbo, player_lantern_pos) == 0x120u);

/// 16-byte push constant for `rt_restir_di_atrous.comp`.
struct alignas(16) RtRestirDiAtrousPush {
    s32 step_size{1};
    u32 pass_idx{0u};
    float phi_luma{1.2f};
    float phi_normal{64.0f};
};
static_assert(sizeof(RtRestirDiAtrousPush) == 16u);

/// 32-byte push constant for `rt_restir_di_composite.frag`.
struct alignas(16) RtRestirDiCompPush {
    float inv_half_w{0.0f};
    float inv_half_h{0.0f};
    float proj_z{0.0f};
    float proj_w{0.0f};
    float intensity{1.0f};
    float max_dist{96.0f};
    u32 flags{0u};
    float hdr_knee{2.5f};
};
static_assert(sizeof(RtRestirDiCompPush) == 32u);

/// Live telemetry snapshot published for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
struct RtRestirDiStatsSnapshot {
    bool hw_supported{false};
    bool active{false};
    u32 mode{0u}; // 0=Off, 1=EmissiveOnly, 2=FullDirectEmissive
    u32 half_w{0u};
    u32 half_h{0u};
    u32 traced_rays{0u};
    u32 visible_rays{0u};
    u32 spatial_confirm_rays{0u};
    u32 emissive_wins{0u};
    u32 btl_wins{0u};
    u64 vram_bytes{0u};
    float ms_initial{0.0f};
    float ms_spatial{0.0f};
    float ms_temporal{0.0f};
    float ms_atrous{0.0f};
    float ms_composite{0.0f};

    [[nodiscard]] float TotalMs() const noexcept {
        return ms_initial + ms_spatial + ms_temporal + ms_atrous + ms_composite;
    }

    [[nodiscard]] float VisiblePct() const noexcept {
        return (traced_rays > 0u)
                   ? (100.0f * static_cast<float>(visible_rays) / static_cast<float>(traced_rays))
                   : 0.0f;
    }
};

/// Parses `BB_RT_RESTIR_DI` env var:
///   - unset / empty / invalid -> `-1` (use UI setting)
///   - `0` / `off`             -> `0` (Off)
///   - `1` / `emissive`        -> `1` (Emissive Lights)
///   - `2` / `full`            -> `2` (Full Direct + Emissive)
[[nodiscard]] inline int ParseRtRestirDiEnvOverride(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return -1;
    }
    if (std::strcmp(raw, "0") == 0 || std::strcmp(raw, "off") == 0 ||
        std::strcmp(raw, "OFF") == 0) {
        return 0;
    }
    if (std::strcmp(raw, "1") == 0 || std::strcmp(raw, "emissive") == 0 ||
        std::strcmp(raw, "EMISSIVE") == 0) {
        return 1;
    }
    if (std::strcmp(raw, "2") == 0 || std::strcmp(raw, "full") == 0 ||
        std::strcmp(raw, "FULL") == 0) {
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

/// Clamps developer ReSTIR DI intensity multiplier (`0.20..2.50`, default `1.00`).
[[nodiscard]] constexpr float ClampRtRestirDiIntensity(float raw) noexcept {
    if (!(raw >= 0.20f)) {
        return 0.20f;
    }
    if (raw > 2.50f) {
        return 2.50f;
    }
    return raw;
}

/// Packs `GpuRestirDiReservoir::w1[3]` metadata word.
[[nodiscard]] inline u32 PackRestirDiMeta(u32 M, u32 flags, float r_core_m,
                                          float spec_gain) noexcept {
    const u32 m8 = std::min(M, 255u);
    const u32 f8 = flags & 0xFFu;
    const u32 rc = static_cast<u32>(
        std::clamp(std::lrint(std::clamp(r_core_m, 0.01f, 2.55f) * 100.0f), 1L, 255L));
    const u32 sg = static_cast<u32>(
        std::clamp(std::lrint(std::clamp(spec_gain, 0.0f, 3.98f) * 64.0f), 0L, 255L));
    return m8 | (f8 << 8u) | (rc << 16u) | (sg << 24u);
}

/// Computes exact half-res image + reservoir buffer VRAM footprint for `VkRtRestirDiPass` at
/// full scene resolution `(full_w, full_h)` (matches `VkRtRestirDiPass::EnsureTargets`).
[[nodiscard]] constexpr u64 ComputeRtRestirDiVramBytes(u32 full_w, u32 full_h) noexcept {
    const u64 hw = (static_cast<u64>(full_w) + 1ull) / 2ull;
    const u64 hh = (static_cast<u64>(full_h) + 1ull) / 2ull;
    const u64 half_px = hw * hh;
    // 2 x ping-pong 32 B reservoirs (64 B/px)
    // + 2 x R32Uint packed G-Buffer history (8 B/px)
    // + 4 x B10G11R11F (raw/ping diff + raw/ping spec, 16 B/px)
    // + 4 x RGBA16F (ping-pong temporal diff/spec history, 32 B/px)
    // = 120 B per half-res pixel (~105.5 MiB @ 2560x1440; 0 B when Off).
    return half_px * 120ull;
}

static_assert(ComputeRtRestirDiVramBytes(2560u, 1440u) <= kRtRestirDiVramBudget1440pBytes,
              "1440p PT-2C ReSTIR DI VRAM footprint must stay within 112 MiB budget");

} // namespace Vulkan

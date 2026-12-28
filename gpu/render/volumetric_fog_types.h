// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 (v1.3.9-beta): Native Volumetric Froxel Fog — Shared Pure C++20 POD & Math Contracts.
//
// Zero Vulkan dependencies; shared across:
//   - `gpu/render/vk_volumetric_fog.{h,cpp}` (Vulkan 1.3 compute froxel pipeline)
//   - `gpu/render/shaders/volumetric_fog_{inject,integrate}.comp` & `volumetric_fog_apply.frag`
//   - `tests/test_volumetric_fog.cpp` (math, SPIR-V validation & live Vulkan compute dispatch tests)
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace Vulkan {

/// Volumetric Froxel Fog quality/intensity mode (0 = Off [default], 1 = Subtle, 2 = Atmospheric).
enum class VolumetricFogMode : uint8_t {
    Off = 0,         ///< Disabled: 0.00 ms GPU/CPU overhead, 0 B VRAM allocated.
    Subtle = 1,      ///< Restrained Gothic moonlight shafts & soft fire/lantern halos.
    Atmospheric = 2, ///< Richer volumetric shafts & low-lying mist (still GPARAM-locked, zero washout).
};

/// Froxel grid constants.
inline constexpr uint32_t kVolFogGridW = 160u;
inline constexpr uint32_t kVolFogGridH = 90u;
inline constexpr uint32_t kVolFogTightGridW = 128u;
inline constexpr uint32_t kVolFogTightGridH = 72u;
inline constexpr uint32_t kVolFogSlicesZ = 64u;

/// Default logarithmic Z range in meters (`0.25 m .. 120.0 m`).
inline constexpr float kVolFogDefaultNearZ = 0.25f;
inline constexpr float kVolFogDefaultFarZ = 120.0f;

/// Conservative Mie anisotropy (strictly within `[0.55, 0.65]` per art-direction contract).
inline constexpr float kVolFogDefaultMieG = 0.60f;

/// UBO feature/validity flags (`VolFogUbo::flags[0]`).
inline constexpr uint32_t kVolFogFlagHistValid      = 1u << 0u; ///< Previous frame froxel history valid
inline constexpr uint32_t kVolFogFlagHasCsm         = 1u << 1u; ///< Live 4-cascade CSM atlas & matrices bound
inline constexpr uint32_t kVolFogFlagHasDirLight    = 1u << 2u; ///< Live ps_d92266b9 directional Moon/Sun CB bound
inline constexpr uint32_t kVolFogFlagHasFogCb       = 1u << 3u; ///< Live ps_32e47788 GPARAM FogBank CB bound
inline constexpr uint32_t kVolFogFlagHasClustered   = 1u << 4u; ///< Live VkClusteredLightPass buffers bound
inline constexpr uint32_t kVolFogFlagClusterZNegFwd = 1u << 5u; ///< 0 for Bloodborne D3D +Z forward
inline constexpr uint32_t kVolFogFlagHasG0Lset      = 1u << 6u; ///< Live GBuffer0 (.w = lset_idx) texture bound
inline constexpr uint32_t kVolFogFlagDisableJitter  = 1u << 7u; ///< Deterministic center Z sample (tests/debug)

/// Hardware-scaled froxel grid sizing (`160x90x64` normal, `128x72x64` on `<= 6.5 GiB` GPUs).
struct VolumetricFogGridProfile {
    bool tight_vram{false};
    uint32_t width{kVolFogGridW};
    uint32_t height{kVolFogGridH};
    uint32_t depth{kVolFogSlicesZ};
    uint64_t bytes_per_volume{0u};
    uint64_t total_vram_bytes{0u}; ///< 2 ping-pong scatter volumes + 1 integrated LUT (RGBA16F)
};

[[nodiscard]] inline VolumetricFogGridProfile ComputeVolumetricFogGridProfile(
    bool tight_vram) noexcept {
    VolumetricFogGridProfile p{};
    p.tight_vram = tight_vram;
    p.width = tight_vram ? kVolFogTightGridW : kVolFogGridW;
    p.height = tight_vram ? kVolFogTightGridH : kVolFogGridH;
    p.depth = kVolFogSlicesZ;
    // RGBA16F = 8 bytes per voxel; 3 persistent 3D volumes (scatter[0], scatter[1], integrated).
    p.bytes_per_volume = static_cast<uint64_t>(p.width) * p.height * p.depth * 8ull;
    p.total_vram_bytes = p.bytes_per_volume * 3ull;
    return p;
}

/// Sanitized logarithmic slice parameters.
struct VolumetricFogDepthParams {
    float near_z{kVolFogDefaultNearZ};
    float far_z{kVolFogDefaultFarZ};
    float log_ratio{6.17378610f};
    float inv_log_ratio{1.0f / 6.17378610f};
};

[[nodiscard]] inline VolumetricFogDepthParams ComputeVolFogDepthParams(
    float raw_near = kVolFogDefaultNearZ, float raw_far = kVolFogDefaultFarZ) noexcept {
    VolumetricFogDepthParams dp{};
    const float n = (std::isfinite(raw_near) && raw_near >= 0.05f) ? raw_near : kVolFogDefaultNearZ;
    const float f = (std::isfinite(raw_far) && raw_far > n * 2.0f) ? raw_far : kVolFogDefaultFarZ;
    dp.near_z = std::clamp(n, 0.05f, 4.0f);
    dp.far_z = std::clamp(f, dp.near_z * 4.0f, 512.0f);
    dp.log_ratio = std::log(dp.far_z / dp.near_z);
    dp.inv_log_ratio = (dp.log_ratio > 1e-6f) ? (1.0f / dp.log_ratio) : 0.0f;
    return dp;
}

/// Computes exact `[z_front, z_mid, z_back]` in meters for froxel slice `iz in [0, slices_z - 1]`.
inline void ComputeVolFogSliceBounds(uint32_t iz, uint32_t slices_z,
                                     const VolumetricFogDepthParams& dp, float& out_z_front,
                                     float& out_z_mid, float& out_z_back) noexcept {
    const float inv_sz = 1.0f / static_cast<float>(std::max(slices_z, 1u));
    const float f0 = static_cast<float>(iz) * inv_sz;
    const float fm = (static_cast<float>(iz) + 0.5f) * inv_sz;
    const float f1 = static_cast<float>(iz + 1u) * inv_sz;
    out_z_front = dp.near_z * std::exp(dp.log_ratio * f0);
    out_z_mid = dp.near_z * std::exp(dp.log_ratio * fm);
    out_z_back = dp.near_z * std::exp(dp.log_ratio * f1);
}

/// Maps linear positive view Z `view_z` to normalized 3D texture coordinate `w in [0, 1]`.
/// Exact inverse of `z_mid(iz)` at texel center `w = (iz + 0.5) / slices_z` (zero half-slice bias).
[[nodiscard]] inline float ComputeVolFogDepthToW(float view_z,
                                                 const VolumetricFogDepthParams& dp) noexcept {
    if (!std::isfinite(view_z) || view_z <= dp.near_z) {
        return 0.0f;
    }
    if (view_z >= dp.far_z) {
        return 1.0f;
    }
    return std::clamp(std::log(view_z / dp.near_z) * dp.inv_log_ratio, 0.0f, 1.0f);
}

/// Inverse of `ComputeVolFogDepthToW`: maps `w in [0, 1]` back to linear view Z in meters.
[[nodiscard]] inline float ComputeVolFogWToDepth(float w,
                                                 const VolumetricFogDepthParams& dp) noexcept {
    const float wc = std::clamp(w, 0.0f, 1.0f);
    return dp.near_z * std::exp(dp.log_ratio * wc);
}

/// Normalized Henyey-Greenstein phase function over the unit sphere (`integral = 1.0`).
/// `cos_theta = dot(V_ray, L_dir)` (`+1` when looking directly toward light source).
[[nodiscard]] inline float HenyeyGreensteinPhase(float cos_theta, float g) noexcept {
    constexpr float kInvFourPi = 0.07957747154594767f;
    const float gc = std::clamp(g, -0.95f, 0.95f);
    const float c = std::clamp(cos_theta, -1.0f, 1.0f);
    const float g2 = gc * gc;
    const float denom = std::max(1.0f + g2 - 2.0f * gc * c, 1e-4f);
    return kInvFourPi * (1.0f - g2) / (denom * std::sqrt(denom));
}

/// Analytic energy-conserving exponential transmittance step (matching `volumetric_fog_integrate.comp`).
inline void IntegrateVolFogStep(const std::array<float, 3>& scatter_density, float sigma_t,
                                float ds, std::array<float, 3>& acc_inscatter,
                                float& acc_transmittance) noexcept {
    const float safe_ds = std::max(ds, 0.0f);
    const float safe_ext = std::max(sigma_t, 0.0f);
    const float step_T = std::exp(-safe_ext * safe_ds);
    const float int_factor =
        (safe_ext > 1e-5f) ? ((1.0f - step_T) / safe_ext) : safe_ds;
    for (int c = 0; c < 3; ++c) {
        const float s = std::max(scatter_density[c], 0.0f);
        acc_inscatter[c] += acc_transmittance * (s * int_factor);
    }
    acc_transmittance *= step_T;
}

/// Mode preset art-direction calibration (strictly restrained Gothic atmosphere).
struct VolFogArtTuning {
    float sigma_base{0.0f};      ///< Base volumetric extinction coefficient (m^-1)
    float dir_gain{0.0f};        ///< Directional Moon/Sun shaft scattering gain
    float local_gain{0.0f};      ///< Local fire/lantern/torch halo scattering gain
    float mie_g{kVolFogDefaultMieG};
    float ambient_gain{0.0f};    ///< Restrained unshadowed GPARAM ambient mist gain
    float height_strength{0.0f}; ///< Low-lying ground mist emphasis
    float temporal_blend{0.90f}; ///< Steady-state temporal history weight
};

[[nodiscard]] inline VolFogArtTuning ComputeVolFogArtTuning(int mode,
                                                            float intensity_scale = 1.0f) noexcept {
    VolFogArtTuning t{};
    if (mode <= 0) {
        return t;
    }
    // Intensity linearly scales physical medium density (`sigma_base`) only — scattering gains
    // (`dir_gain`, `local_gain`, `ambient_gain`) are physical albedos/cross-sections and MUST NOT
    // multiply by `scale` a second time (which caused quadratic `scale^2 = 4x` blowout at 200%).
    const float scale = std::clamp(intensity_scale, 0.0f, 3.0f);
    if (mode == 1) {
        // Subtle: crisp moonlight shafts, deep Gothic shadow contrast & focused fire/lantern halos.
        t.sigma_base = 0.0014f * scale;
        t.dir_gain = 1.60f;
        t.local_gain = 11.5f;
        t.mie_g = 0.58f;
        t.ambient_gain = 0.50f;
        t.height_strength = 0.65f;
        t.temporal_blend = 0.90f;
    } else {
        // Atmospheric: richer cathedral god rays, drifting low mist & warm focused fire halos;
        // keeps stone arches & upper Moon sky crisp and high-contrast even at 200-300%.
        t.sigma_base = 0.0022f * scale;
        t.dir_gain = 2.05f;
        t.local_gain = 16.0f;
        t.mie_g = 0.60f;
        t.ambient_gain = 0.58f;
        t.height_strength = 0.90f;
        t.temporal_blend = 0.90f;
    }
    return t;
}

/// 96-byte std430 persistent scene-atmosphere state written by `volumetric_fog_resolve.comp`
/// and read uniformly by all `160x90x64` froxels in `volumetric_fog_inject.comp`.
struct alignas(16) VolFogSceneState {
    float fcol1_f188[4]{};   // .rgb = GPARAM radial fog color, .w = f188
    float fcol2_f210[4]{};   // .rgb = GPARAM height fog color, .w = f210
    float fog_rad_h[4]{};    // .x = f191, .y = f194, .z = f213, .w = f216
    float dir_L0_shw[4]{};   // .xyz = normalized world L0_dir, .w = sh_w.x
    float dir_D0_f219[4]{};  // .rgb = clamped D0, .w = live f219 (cam Y height offset)
    uint32_t meta[4]{};      // .x = valid, .y = resolved_lset, .z = has_dir, .w = has_fog
};
static_assert(sizeof(VolFogSceneState) == 96u);
static_assert(alignof(VolFogSceneState) == 16u);

/// 256-byte std140 Uniform Buffer mirrored 1:1 in `volumetric_fog_{resolve,inject,integrate}.comp`.
struct alignas(16) VolFogUbo {
    float inv_view[12]{};      // 3x4 rows: View -> World (col 3 = camera eye world position)
    float reproject[12]{};     // 3x4 rows: prev_view * cur_inv_view
    float cur_proj[4]{};       // x_scale, y_scale (+Y down), z_scale, z_offset
    float prev_proj[4]{};      // previous frame projection
    float grid_depth[4]{};     // x=near_z, y=far_z, z=log_ratio, w=inv_log_ratio
    float cluster_depth[4]{};  // x=cl_z_near, y=cl_inv_log_far_over_near, z=cl_tiles_x, w=cl_tiles_y
    float art_params[4]{};     // x=sigma_base, y=dir_gain, z=local_gain, w=mie_g
    float art_params2[4]{};    // x=ambient_gain, y=height_strength, z=temporal_blend, w=cam_speed
    uint32_t grid_dims[4]{};   // x=grid_w, y=grid_h, z=slices_z, w=frame_idx
    uint32_t offsets0[4]{};    // x=csm_b0_dw, y=csm_b1_dw, z=dir_d0_dw, w=fog_d0_dw
    uint32_t cluster_ctrl[4]{};// x=cl_light_count, y=cl_spot_count, z=cl_slices_z, w=csm_dyn_mask
    uint32_t flags[4]{};       // x=flags_bits, y=mode(1/2), z=wind_time_bits, w=pad1
};
static_assert(sizeof(VolFogUbo) == 256u);
static_assert(alignof(VolFogUbo) == 16u);
static_assert(offsetof(VolFogUbo, inv_view) == 0u);
static_assert(offsetof(VolFogUbo, reproject) == 48u);
static_assert(offsetof(VolFogUbo, cur_proj) == 96u);
static_assert(offsetof(VolFogUbo, prev_proj) == 112u);
static_assert(offsetof(VolFogUbo, grid_depth) == 128u);
static_assert(offsetof(VolFogUbo, cluster_depth) == 144u);
static_assert(offsetof(VolFogUbo, art_params) == 160u);
static_assert(offsetof(VolFogUbo, art_params2) == 176u);
static_assert(offsetof(VolFogUbo, grid_dims) == 192u);
static_assert(offsetof(VolFogUbo, offsets0) == 208u);
static_assert(offsetof(VolFogUbo, cluster_ctrl) == 224u);
static_assert(offsetof(VolFogUbo, flags) == 240u);

/// 32-byte push constants for Pass 3 (`volumetric_fog_apply.frag`).
struct alignas(16) VolFogApplyPushConstants {
    float proj_z_scale{1.0000333f};
    float proj_z_offset{-0.1f};
    float near_z{kVolFogDefaultNearZ};
    float far_z{kVolFogDefaultFarZ};
    float inv_log_ratio{1.0f / 6.17378610f};
    float sky_inscatter_scale{0.65f};
    float sky_transmittance_weight{0.35f};
    uint32_t flags{0u};
};
static_assert(sizeof(VolFogApplyPushConstants) == 32u);
static_assert(alignof(VolFogApplyPushConstants) == 16u);

} // namespace Vulkan

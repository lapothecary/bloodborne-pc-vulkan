// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"
#include "gcn/sharps.h"

namespace Vulkan::SamplerLodBiasPolicy {

/// Stage-B `NativeSamplerStageBEntry` variant indices:
///   [0] = gfx_color          (receives upscaler `sampler_lod_bias`, validated against `bias_bits`)
///   [1] = cs_color           (compute draw, validated against `bias_bits`)
///   [2] = depth              (compare/depth sampler, `mipLodBias = 0.0f`, ignores `bias_bits`)
///   [3] = gfx_color_unbiased (explicit-LOD / array sampler, `mipLodBias = 0.0f`,
///                             ignores `bias_bits` per Vulkan §16.8.7)
///   [4] = gfx_cube_clamp     (pure PS4-cube-as-2DArray sampler, `mipLodBias = 0.0f`, ignores
///                             `bias_bits`, forces `clamp_x/y = ClampLastTexel` (`eClampToEdge`)
///                             so bilinear taps near face seams never wrap across mips 0..N)
inline constexpr u32 kStageBVariantCount = 5u;
inline constexpr u32 kStageBVariantGfxColor = 0u;
inline constexpr u32 kStageBVariantCsColor = 1u;
inline constexpr u32 kStageBVariantDepth = 2u;
inline constexpr u32 kStageBVariantGfxColorUnbiased = 3u;
inline constexpr u32 kStageBVariantGfxCubeClamp = 4u;

/// MT `MtSamplerPublishEntry` handle slots (graphics-only):
///   [0] = gfx_color
///   [1] = depth
///   [2] = gfx_color_unbiased
///   [3] = gfx_cube_clamp
inline constexpr u32 kMtSlotCount = 4u;
inline constexpr u32 kMtSlotGfxColor = 0u;
inline constexpr u32 kMtSlotDepth = 1u;
inline constexpr u32 kMtSlotGfxColorUnbiased = 2u;
inline constexpr u32 kMtSlotGfxCubeClamp = 3u;

[[nodiscard]] constexpr u32 SelectStageBVariant(bool is_depth, bool pipeline_is_compute,
                                                bool no_lod_bias,
                                                bool cube_clamp_edge = false) noexcept {
    return is_depth
               ? kStageBVariantDepth
               : (pipeline_is_compute
                      ? kStageBVariantCsColor
                      : (cube_clamp_edge ? kStageBVariantGfxCubeClamp
                                         : (no_lod_bias ? kStageBVariantGfxColorUnbiased
                                                        : kStageBVariantGfxColor)));
}

[[nodiscard]] constexpr bool StageBVariantUsesLodBias(u32 variant) noexcept {
    return variant < kStageBVariantDepth;
}

[[nodiscard]] constexpr bool StageBVariantUsesCubeClamp(u32 variant) noexcept {
    return variant == kStageBVariantGfxCubeClamp;
}

[[nodiscard]] constexpr u32 SelectMtSlot(bool is_depth, bool no_lod_bias,
                                         bool cube_clamp_edge = false) noexcept {
    return is_depth ? kMtSlotDepth
                    : (cube_clamp_edge ? kMtSlotGfxCubeClamp
                                       : (no_lod_bias ? kMtSlotGfxColorUnbiased
                                                      : kMtSlotGfxColor));
}

[[nodiscard]] constexpr bool MtSlotUsesCubeClamp(u32 slot) noexcept {
    return slot == kMtSlotGfxCubeClamp;
}

[[nodiscard]] constexpr float EffectiveLodBias(float sampler_lod_bias, bool is_depth,
                                               bool no_lod_bias,
                                               bool cube_clamp_edge = false) noexcept {
    return (is_depth || no_lod_bias || cube_clamp_edge) ? 0.0f : sampler_lod_bias;
}

constexpr void ApplyCubeClampToEdge(Gcn::Sampler& sharp, bool cube_clamp_edge) noexcept {
    if (cube_clamp_edge) {
        sharp.clamp_x = Gcn::ClampMode::ClampLastTexel;
        sharp.clamp_y = Gcn::ClampMode::ClampLastTexel;
    }
}

} // namespace Vulkan::SamplerLodBiasPolicy

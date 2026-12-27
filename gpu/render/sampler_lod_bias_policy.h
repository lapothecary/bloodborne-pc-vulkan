// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"

namespace Vulkan::SamplerLodBiasPolicy {

/// Stage-B `NativeSamplerStageBEntry` variant indices:
///   [0] = gfx_color (receives upscaler `sampler_lod_bias`, validated against `bias_bits`)
///   [1] = cs_color  (compute draw, validated against `bias_bits`)
///   [2] = depth     (compare/depth sampler, `mipLodBias = 0.0f`, ignores `bias_bits`)
///   [3] = gfx_color_unbiased (explicit-LOD / cubemap / array sampler, `mipLodBias = 0.0f`,
///                             ignores `bias_bits` per Vulkan §16.8.7)
inline constexpr u32 kStageBVariantCount = 4u;
inline constexpr u32 kStageBVariantGfxColor = 0u;
inline constexpr u32 kStageBVariantCsColor = 1u;
inline constexpr u32 kStageBVariantDepth = 2u;
inline constexpr u32 kStageBVariantGfxColorUnbiased = 3u;

/// MT `MtSamplerPublishEntry` handle slots (graphics-only):
///   [0] = gfx_color
///   [1] = depth
///   [2] = gfx_color_unbiased
inline constexpr u32 kMtSlotCount = 3u;
inline constexpr u32 kMtSlotGfxColor = 0u;
inline constexpr u32 kMtSlotDepth = 1u;
inline constexpr u32 kMtSlotGfxColorUnbiased = 2u;

[[nodiscard]] constexpr u32 SelectStageBVariant(bool is_depth, bool pipeline_is_compute,
                                                bool no_lod_bias) noexcept {
    return is_depth ? kStageBVariantDepth
                    : (pipeline_is_compute ? kStageBVariantCsColor
                                           : (no_lod_bias ? kStageBVariantGfxColorUnbiased
                                                          : kStageBVariantGfxColor));
}

[[nodiscard]] constexpr bool StageBVariantUsesLodBias(u32 variant) noexcept {
    return variant < kStageBVariantDepth;
}

[[nodiscard]] constexpr u32 SelectMtSlot(bool is_depth, bool no_lod_bias) noexcept {
    return is_depth ? kMtSlotDepth
                    : (no_lod_bias ? kMtSlotGfxColorUnbiased : kMtSlotGfxColor);
}

[[nodiscard]] constexpr float EffectiveLodBias(float sampler_lod_bias, bool is_depth,
                                               bool no_lod_bias) noexcept {
    return (is_depth || no_lod_bias) ? 0.0f : sampler_lod_bias;
}

} // namespace Vulkan::SamplerLodBiasPolicy

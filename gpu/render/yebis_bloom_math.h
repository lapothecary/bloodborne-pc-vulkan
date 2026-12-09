// SPDX-License-Identifier: GPL-2.0-or-later
// Exact PS4 Yebis2 Bloom / Glare mathematical parity helpers sealed from CUSA03173 eboot.bin:
//   - Bright-Pass hyperbolic RemapFactor: eboot.bin 0xc2831f..0xc28362 & ps_4eb5a42f
//   - Bloom composite luminance gamma (DrawRectGPU_MadLumGammaTn):
//       * GPARAM 0x0fc -> sub_bb3c30 (ppfx+0xc40) -> 0xbee010 (glareCtx+0x1a8)
//       * CRenderGlare::GenerateGlare_Bloom_CompositeSubLevels: 0xc0132f..0xc01955
//       * DrawRectGPU_MadLumGammaTn: 0xc26ce0..0xc26f36
//         - 0xc26d0a..0xc26d25: skips luminance gamma when gamma <= 0.0f or gamma == 1.0f
//         - 0xc26f1b..0xc26f23: passes inv_gamma = 1.0f / gamma to PS_MadLumGammaT1..T16
//       * PS_MadLumGammaT1/T2 GCN2 bytecode (eboot.bin file offsets 0x3021f52, 0x3024dca):
//         lum = (R + G + B) * (1/3); lum_c = clamp(lum, 0.0, 64000.0);
//         out_rgb = (rgb / (lum + 2.38418579e-7)) * pow(lum_c, 1.0 / gamma).
#pragma once

#include <algorithm>
#include <cmath>

namespace Vulkan {

inline constexpr float kYebisThird = 0.333333343f;
inline constexpr float kYebisLumaEps = 2.38418579e-7f;
inline constexpr float kYebisMaxHdrLum = 64000.0f;
inline constexpr float kYebisBloomRemapMax = 16.0f;

// Returns the exact exponent passed by PS4 Yebis2 DrawRectGPU_MadLumGammaTn (0xc26f1b..0xc26f23).
// Returns 1.0f (identity / skip) when gamma is non-finite, <= 0.0f (e.g. s26_00_0010 id=2), or ~1.0f.
inline float ComputeYebisInvBloomLuminanceGamma(float bloom_luma_gamma) noexcept {
    if (!std::isfinite(bloom_luma_gamma) || bloom_luma_gamma <= 0.0f ||
        std::abs(bloom_luma_gamma - 1.0f) <= 1e-4f) {
        return 1.0f;
    }
    // Bloodborne cutscenes span 0.43..1.81 (inv_gamma 0.552..2.326); clamp only extreme invalid values.
    return std::clamp(1.0f / bloom_luma_gamma, 0.1f, 10.0f);
}

// Exact PS4 Yebis2 Bright-Pass hyperbolic RemapFactor curve (eboot.bin 0xc2831f & ps_4eb5a42f).
// Valid for all remap_factor > 0 (including > 1.0 such as s21_00_0010 id=316 with remap = 6.00).
inline float EvalYebisBrightPassGain(float excess, float remap_factor) noexcept {
    if (!(excess > 0.0f) || !std::isfinite(excess)) {
        return 0.0f;
    }
    const float remap = std::clamp(remap_factor, 0.0f, kYebisBloomRemapMax);
    if (remap > 0.01f && std::abs(remap - 1.0f) > 1e-3f) {
        const float r2 = remap * remap;
        const float k0 = (4.0f / r2) - 2.0f;
        const float k1 = 0.5f * r2;
        const float rad = std::max(excess * (k0 + excess) + 1.0f, 0.0f);
        return k1 * (excess + std::sqrt(rad) - 1.0f);
    }
    return excess;
}

// Exact PS4 Yebis2 PS_MadLumGammaTn luminance-preserving gamma curve applied to the final
// weighted bloom sum (before vignette and post-tonemap screen-blend).
inline void ApplyYebisMadLumGamma(float& r, float& g, float& b, float inv_luma_gamma) noexcept {
    if (std::abs(inv_luma_gamma - 1.0f) <= 1e-3f) {
        return;
    }
    const float lum = (r + g + b) * kYebisThird;
    if (!(lum > 0.0f)) {
        return;
    }
    const float lum_c = std::min(lum, kYebisMaxHdrLum);
    const float new_lum = std::exp2(std::log2(lum_c) * inv_luma_gamma);
    const float scale = new_lum / (lum + kYebisLumaEps);
    r *= scale;
    g *= scale;
    b *= scale;
}

} // namespace Vulkan

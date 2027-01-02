// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: saving to and preloading from the pipeline cache on disk (pipeline_store.h).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/hash.h"
#include "common/serdes.h"
#include "core/emulator_settings.h"
#include "render/blob_store.h"
#include "render/direct_shaders.h"
#include "render/pipeline_cache.h"
#include "render/pipeline_store.h"
#include "render/recipe_catalog.h"
#include "shader/backend/spirv/native_shaders.h"
#include "shader/backend/spirv/spirv_opt.h"
#include "shader/info.h"
#include "shader/specialization.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

BbCache::BlobStore& Store() {
    return BbCache::BlobStore::Instance();
}

std::string MetaName(u64 perm_hash) {
    return fmt::format("{:#018x}", perm_hash);
}

std::string BinaryName(u64 pgm_hash, size_t perm_idx, u64 spec_digest) {
    if (Shader::Backend::SPIRV::IsSpvPatchedLightAccPsHash(pgm_hash)) {
        return fmt::format("ltb2_{:#018x}_{}_{:016x}", pgm_hash, perm_idx, spec_digest);
    }
    return fmt::format("{:#018x}_{}_{:016x}", pgm_hash, perm_idx, spec_digest);
}

bool IsOpt33Phase2ShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Phase 2.1a: Fullscreen Deferred PBR, Deferred AO & Light Composite
    case 0x00000000d92266b9ULL:
    case 0x0000000031b90cc5ULL:
    case 0x000000003fe9e964ULL:
    case 0x0000000032e47788ULL:
    // Phase 2.2: Screen-Space Shadow Bilateral Blur
    case 0x0000000011ffdfb5ULL:
    // Phase 2.1b: VSM Point-Light (1..4) & Spot-Light (1..4) Deferred PBR
    case 0x00000000e96447c3ULL:
    case 0x00000000a22c7f71ULL:
    case 0x000000006b42fc89ULL:
    case 0x000000000ef50047ULL:
    case 0x00000000bae5454eULL:
    case 0x00000000896e7242ULL:
    case 0x0000000002cd8f9bULL:
    case 0x000000008ea5be99ULL:
    // Phase 2.1b: Point-Light Blinn-H (1..12) & Phong-R (1..12) Deferred PBR
    case 0x00000000370174f7ULL:
    case 0x00000000600f86b0ULL:
    case 0x0000000089f9ee3eULL:
    case 0x00000000149432ffULL:
    case 0x000000005de04266ULL:
    case 0x000000005d7150daULL:
    case 0x000000008d5387d9ULL:
    case 0x00000000f81596cdULL:
    case 0x000000000b2ace4cULL:
    case 0x00000000201cb43dULL:
    case 0x000000005f76eb3dULL:
    case 0x00000000799bfa32ULL:
    case 0x000000007cc2c044ULL:
    case 0x00000000186d69d5ULL:
    case 0x00000000d22cbfd1ULL:
    case 0x000000003105494cULL:
    case 0x00000000d75fe2ffULL:
    case 0x0000000007d07cf3ULL:
    case 0x00000000f2531727ULL:
    case 0x00000000c6edb19aULL:
    case 0x00000000b59b4c4eULL:
    case 0x00000000505ebdbeULL:
    case 0x0000000022b357f3ULL:
    case 0x000000009f9ef267ULL:
    // Phase 2.3: Yebis 2 Post-FX (UAV Image Clear, DoF/Glare Downsample & Bokeh, Tonemap, Gamma)
    case 0x000000009a9cf8a9ULL:
    case 0x00000000265a6d2dULL:
    case 0x00000000a2c4f30aULL:
    case 0x00000000ff902740ULL:
    case 0x00000000e80526ccULL:
    case 0x0000000038d65b32ULL:
    case 0x000000005e67d866ULL:
    case 0x000000005c02eaf8ULL:
    // Phase 2.4: G-Buffer 6-MRT (Skinned 4-bone VS, 6 Alpha-Cutout PS, 9 Opaque PS)
    case 0x000000003deaa573ULL:
    case 0x000000001c3953c6ULL:
    case 0x0000000070bb42afULL:
    case 0x00000000998b035eULL:
    case 0x000000002140da2bULL:
    case 0x00000000a89e01e9ULL:
    case 0x00000000dbeccd9cULL:
    case 0x00000000bb10e440ULL:
    case 0x00000000e21e283aULL:
    case 0x000000008aba0ecdULL:
    case 0x00000000ca7226ecULL:
    case 0x00000000e54449c7ULL:
    case 0x0000000050287a64ULL:
    case 0x0000000052738b8aULL:
    case 0x00000000dbb222ebULL:
    case 0x000000009e3394c8ULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt35Phase5ShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Phase 5.3: G-Buffer 2b Foliage/Cutout native VS + uniform detail/probe early-out PS
    case 0x00000000ddbe557eULL:
    case 0x00000000803b9d24ULL:
    case 0x00000000b10c4f55ULL:
    case 0x00000000e859b6d9ULL:
    case 0x00000000e21e283aULL:
    case 0x0000000070bb42afULL:
    case 0x0000000052738b8aULL:
    // Step 2.3 (Sub-batch 1): Bloom/Glare, MotionBlur tile dilate, SSR Hi-Z, ConstFill, Scaleform BGRA
    case 0x0000000057f3b8c2ULL:
    case 0x000000004eb5a42fULL:
    case 0x00000000abf92450ULL:
    case 0x0000000001ae5388ULL:
    case 0x000000009eb30215ULL:
    case 0x000000004baeaa00ULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt36BgraFixShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Mixed RGBA/BGRA specialization fix (kBgraExport constant_id = 0)
    case 0x0000000057f3b8c2ULL: // ps_57f3b8c2_bloom_copy
    case 0x00000000f7229091ULL: // ps_f7229091_bgra_blit
    case 0x000000008c08444cULL: // ps_8c08444c_blur13
    case 0x00000000ed4c7668ULL: // ps_ed4c7668_lut3d
        return true;
    default:
        return false;
    }
}

bool IsOpt38StageC2ShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Stage C2: GXSssBlurX/Y loc1 fix + 6-MRT G-Buffer cutout 0f54e5f9 + MotBlur combine d3c8bb21
    case 0x000000002eacb983ULL:
    case 0x000000008c13b984ULL:
    case 0x000000000f54e5f9ULL:
    case 0x00000000d3c8bb21ULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt46MotBlurObjFpsShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Remaster-v2 Stage 1.3: FPS-normalized 8-bit Object-Velocity encoding + Native PostFX exact scale
    case 0x0000000034bc187cULL:
    case 0x00000000749e4f9eULL:
    case 0x00000000b25e4faeULL:
    case 0x00000000d3c8bb21ULL:
    case 0x00000000e0305cefULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt40RemasterSsgiShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Remaster-v2 Performance Audit (opt54): Half-Res SSGI moved out of ps_32e47788 + PCSS umbra early-out in ps_f55643de
    case 0x0000000032e47788ULL:
    case 0x00000000f55643deULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt39RemasterPcssShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Remaster-v2 Stage 1.2: PCSS contact-hardening soft shadows (4K CSM + 6 cubemap VSM point-light shaders)
    case 0x00000000f55643deULL:
    case 0x000000006b42fc89ULL:
    case 0x000000000ef50047ULL:
    case 0x00000000a22c7f71ULL:
    case 0x00000000e96447c3ULL:
    case 0x00000000f40da260ULL:
    case 0x00000000b5b52d63ULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt37StageC1ShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Stage C1: 4K shadow depth, motion blur alpha velocity
    case 0x000000007cde8e5fULL:
    case 0x00000000b25e4faeULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt49RemasterFireShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Stage 2.0 Remaster: Native GXFfx Fire & Embers suite (1-MRT + 2-MRT half-res soft particles)
    case 0x00000000832cdf8dULL:
    case 0x000000002e86d610ULL:
    case 0x0000000071c96598ULL:
    case 0x000000005e224cb6ULL:
    case 0x00000000d729c469ULL:
    case 0x0000000020739372ULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt56Pack5ShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Pack #5 (v1.2.3): Native Vulkan 1.3 GLSL 460 for top 5 recurring PS4-SPIRV hotspots
    case 0x00000000a61e325dULL: // Sample13WeightforGlowKernel
    case 0x00000000133eb139ULL: // Deferred Decal_DifSpc 5-MRT
    case 0x000000008a6c7657ULL: // Forward PBR + 4-tap CSM + cutout
    case 0x000000006720ae0dULL: // Forward Lightmap + wrap/SSS + 4-tap CSM + cutout
    case 0x00000000c31bd920ULL: // Forward Lightmap + IBL/SSR + wrap/SSS + 4-tap CSM + cutout
    // Phase 2 (v1.2.4): Native Vulkan 1.3 GLSL 460 for SSAO Gen/Reproj & Bilateral Upscale
    case 0x0000000083da8467ULL: // ScreenSpaceAO2_WithNormalReProj
    case 0x00000000c45c51cbULL: // ScreenSpaceAO2_BilateralUpScale
        return true;
    default:
        return false;
    }
}

bool IsOpt63GlowOptShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Post-Yebis GXGlowFilter bit-exact k=7/8 tap deduplication
    case 0x00000000a61e325dULL: // ps_a61e325d_glow_blur13
        return true;
    default:
        return false;
    }
}

bool IsOpt78ExactBlur13ShaderHash(u64 pgm_hash) noexcept {
    // Restore exact 13-tap PS4 hex kernel in ps_8c08444c_blur13 (removes 5-tap opt63 diamond)
    return pgm_hash == 0x000000008c08444cULL;
}

bool IsOpt79AmdNativeVsShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    // Issue #18: Fix ExtractFirstConsecutiveBufSlot on AMD (needs_buffer_offsets == false) so
    // all 7 native VS shaders using kBufSlot/kFirstBufSlot activate and regenerate any stale
    // cached raw-GCN opt77 SPIR-V blobs automatically.
    case 0x000000008747a367ULL: // vs_8747a367_light_acc
    case 0x0000000024042a9bULL: // vs_24042a9b_scaleform_texgen
    case 0x000000003deaa573ULL: // vs_3deaa573_gbuf_skin4
    case 0x00000000ddbe557eULL: // vs_ddbe557e_gbuf_foliage_skin4
    case 0x00000000803b9d24ULL: // vs_803b9d24_gbuf_foliage_uv2
    case 0x00000000b10c4f55ULL: // vs_b10c4f55_gbuf_foliage_dual_skin4
    case 0x00000000e859b6d9ULL: // vs_e859b6d9_gbuf_foliage_inst_uv2
        return true;
    default:
        return false;
    }
}

bool IsOpt80SsrFiniteClampShaderHash(u64 pgm_hash) noexcept {
    // ps_6c2323c2_ssr_raymarch: restore PS4 FP16 finite clamp (+-65504) & isinf guard + signed-dz
    // thickness parity so additive HDR VFX spikes cannot inject +Inf into the rgba16f SSR pyramid.
    return pgm_hash == 0x000000006c2323c2ULL;
}

bool IsOpt81CsmBlendAndVsmClampShaderHash(u64 pgm_hash) noexcept {
    // ps_f55643de: seamless CSM cascade-border blending (v1.3.2);
    // ps_1ae03d75 / ps_0f61fd27: PS4 FP16 finite saturation & NaN/Inf guard for R16G16Sfloat VSM.
    return pgm_hash == 0x00000000f55643deULL ||
           pgm_hash == 0x000000001ae03d75ULL ||
           pgm_hash == 0x000000000f61fd27ULL;
}

bool IsOpt82BacklitShadowShaderHash(u64 pgm_hash) noexcept {
    // Shadow/cave-occlusion gating on backlit subsurface foliage translucency (6 shaders) +
    // ps_f55643de full 4-cascade 2x2 quadrant promotion & clamp for 21:9 / 32:9 ultrawide (#46).
    switch (pgm_hash) {
    case 0x000000006720ae0dULL:
    case 0x00000000c31bd920ULL:
    case 0x00000000d92266b9ULL:
    case 0x0000000031b90cc5ULL:
    case 0x00000000e96447c3ULL:
    case 0x00000000f40da260ULL:
    case 0x00000000f55643deULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt83XeGtaoShaderHash(u64 pgm_hash) noexcept {
    // Phase 1B: True Intel XeGTAO / Jimenez 2016 3-slice horizon-based AO in both SSAO shaders.
    return pgm_hash == 0x00000000cbbca5dcULL ||
           pgm_hash == 0x0000000083da8467ULL;
}

bool IsOpt92CubeDepthPcssShaderHash(u64 pgm_hash) noexcept {
    // Phase 2 Milestone 2/3/4: True unblurred Depth-PCSS cubemap shadows (4-tap textureGather
    // blocker search + 12-tap Golden-Angle Vogel 2x2 bilinear PCF + 3D receiver-plane projection +
    // smooth normal-offset bias + 32-step zero-grid Screen-Space Point-Light Contact Shadows) in
    // all 8 native deferred shadowed point-light shaders (fx_bits 0x80).
    switch (pgm_hash) {
    case 0x00000000f40da260ULL: // DPointLightShadowed1 (native)
    case 0x00000000b5b52d63ULL: // DPointLightShadowed2 (native)
    case 0x00000000bb2ac1cbULL: // DPointLightShadowed3 (native)
    case 0x00000000205c82b3ULL: // DPointLightShadowed4 (native)
    case 0x00000000e96447c3ULL: // LegacyDPointLightShadowed1 (native)
    case 0x00000000a22c7f71ULL: // LegacyDPointLightShadowed2 (native)
    case 0x000000006b42fc89ULL: // LegacyDPointLightShadowed3 (native)
    case 0x000000000ef50047ULL: // LegacyDPointLightShadowed4 (native)
        return true;
    default:
        return false;
    }
}

bool IsOpt89VsmCubeSeamFixShaderHash(u64 pgm_hash) noexcept {
    // Half-texel UV clamping on Color2DArray cubemap shadow/envmap samples eliminates the 1-px
    // bright seam caused by SS_WrapLinear wrapping across cubemap face edges (#50).
    switch (pgm_hash) {
    case 0x00000000f40da260ULL: // DPointLightShadowed1 (native)
    case 0x00000000b5b52d63ULL: // DPointLightShadowed2 (native)
    case 0x00000000bb2ac1cbULL: // DPointLightShadowed3 (GCN CubeCoords)
    case 0x00000000205c82b3ULL: // DPointLightShadowed4 (GCN CubeCoords)
    case 0x00000000e96447c3ULL: // LegacyDPointLightShadowed1 (native)
    case 0x00000000a22c7f71ULL: // LegacyDPointLightShadowed2 (native)
    case 0x000000006b42fc89ULL: // LegacyDPointLightShadowed3 (native)
    case 0x000000000ef50047ULL: // LegacyDPointLightShadowed4 (native)
    case 0x000000008aa6908eULL: // LegacyPointLightShadowed1 (GCN CubeCoords)
    case 0x000000000a8a518bULL: // LegacyPointLightShadowed2 (GCN CubeCoords)
    case 0x000000005e210809ULL: // LegacyPointLightShadowed3 (GCN CubeCoords)
    case 0x000000002994a496ULL: // LegacyPointLightShadowed4 (GCN CubeCoords)
    case 0x0000000098506debULL: // PointLightShadowed1 (GCN CubeCoords)
    case 0x0000000007aa7c3eULL: // PointLightShadowed2 (GCN CubeCoords)
    case 0x00000000ea36a1b0ULL: // PointLightShadowed3 (GCN CubeCoords)
    case 0x0000000040727870ULL: // PointLightShadowed4 (GCN CubeCoords)
    case 0x0000000052738b8aULL: // Envmap cubemap (native)
    case 0x00000000ca7226ecULL: // Envmap cubemap (native)
    case 0x000000000f54e5f9ULL: // Envmap cubemap G-Buffer foliage alpha (native)
    case 0x00000000133eb139ULL: // Envmap cubemap 5-MRT decal (native)
    case 0x000000002140da2bULL: // Envmap cubemap G-Buffer 6-MRT (native)
    case 0x000000002390c887ULL: // Envmap cubemap G-Buffer 7-MRT (native)
    case 0x0000000050287a64ULL: // Envmap cubemap G-Buffer foliage (native)
    case 0x0000000070bb42afULL: // Envmap cubemap G-Buffer character/foliage (native)
    case 0x000000008a6c7657ULL: // Envmap cubemap forward PBR CSM (native)
    case 0x00000000998b035eULL: // Envmap cubemap G-Buffer alpha (native)
    case 0x000000009e3394c8ULL: // Envmap cubemap G-Buffer foliage (native)
    case 0x00000000a89e01e9ULL: // Envmap cubemap G-Buffer 6-MRT (native)
    case 0x00000000bd1d09f0ULL: // Envmap cubemap mist (native)
    case 0x00000000c31bd920ULL: // Envmap cubemap forward LM IBL CSM (native)
    case 0x00000000e21e283aULL: // Envmap cubemap G-Buffer 6-MRT (native)
    case 0x00000000e54449c7ULL: // Envmap cubemap G-Buffer 6-MRT (native)
        return true;
    default:
        return false;
    }
}

bool IsOpt88CsmFallbackCleanShaderHash(u64 pgm_hash) noexcept {
    // Clean baseline fallback ps_f55643de (main scene uses native CsmNormalShadow with G-Buffer normal).
    return pgm_hash == 0x00000000f55643deULL;
}

bool IsOpt85SsaoUpscaleEdgeFixShaderHash(u64 pgm_hash) noexcept {
    // Asymmetric foreground-depth edge stop in ps_c45c51cb (4x4 XeGTAO bilateral upscale)
    // eliminates 1-2 px bright rim bleed along mid-distance silhouette boundaries (e.g. hood/face).
    return pgm_hash == 0x00000000c45c51cbULL;
}

bool IsOpt84PointLightRadiusClampShaderHash(u64 pgm_hash) noexcept {
    // Physical finite-radius floor (r0 = 0.25 m, capped at 0.5*R) in all 18 inverse-square
    // deferred point/spot light shaders, plus Phase 1B v2 XeGTAO (4-step close-up sampling,
    // 4x4 periodic Bayer dither, exact sign/aspect tangent basis, and 4x4 depth-aware bilateral
    // denoising upscale in ps_c45c51cb).
    switch (pgm_hash) {
    case 0x00000000cbbca5dcULL: // ScreenSpaceAO2_WithNormal (XeGTAO v2)
    case 0x0000000083da8467ULL: // ScreenSpaceAO2_WithNormalReProj (XeGTAO v2)
    case 0x00000000c45c51cbULL: // ScreenSpaceAO2_BilateralUpScale (4x4 bilateral denoise)
    case 0x00000000370174f7ULL: // 1pt
    case 0x00000000600f86b0ULL: // 2pt
    case 0x0000000089f9ee3eULL: // 3pt
    case 0x00000000149432ffULL: // 4pt
    case 0x000000005de04266ULL: // 5pt
    case 0x000000005d7150daULL: // 6pt
    case 0x000000008d5387d9ULL: // 7pt
    case 0x00000000f81596cdULL: // 8pt
    case 0x000000000b2ace4cULL: // 9pt
    case 0x00000000201cb43dULL: // 10pt
    case 0x000000005f76eb3dULL: // 11pt
    case 0x00000000799bfa32ULL: // 12pt
    case 0x00000000f40da260ULL: // 1pt shadowed
    case 0x00000000b5b52d63ULL: // 2pt shadowed
    case 0x0000000002cd8f9bULL: // spot
    case 0x00000000896e7242ULL: // spot
    case 0x000000008ea5be99ULL: // spot
    case 0x00000000bae5454eULL: // spot pbr
        return true;
    default:
        return false;
    }
}

bool IsOpt106NativeVsEdgeStretchShaderHash(u64 pgm_hash) noexcept {
    // Sync all 15 native GLSL vertex shaders with EmitUiEdgeStretch (14-bit lim_y + full_band
    // bit 1, -0.95/-0.30 band threshold, 0.003/0.008 edge tolerances) for ultrawide banners (#101).
    switch (pgm_hash) {
    case 0x00000000061fbbf6ULL:
    case 0x00000000167daba6ULL:
    case 0x000000001ea5a07eULL:
    case 0x0000000024042a9bULL:
    case 0x000000003deaa573ULL:
    case 0x00000000637500e0ULL:
    case 0x000000006a833138ULL:
    case 0x000000007620368bULL:
    case 0x00000000803b9d24ULL:
    case 0x000000008747a367ULL:
    case 0x000000009da6aacbULL:
    case 0x00000000b10c4f55ULL:
    case 0x00000000ddbe557eULL:
    case 0x00000000e859b6d9ULL:
    case 0x00000000ecbef4c7ULL:
        return true;
    default:
        return false;
    }
}

bool IsOpt103RtLightingShaderHash(u64 pgm_hash) noexcept {
    // ps_d92266b9: upstream Sun/Moon alignment bit (buf_offsets2.y bit 21) + dev test baked/fill
    // attenuation byte (buf_offsets[36]).
    // ps_3fe9e964: dev test baked DOL1/DOL2 + flat IBL attenuation byte (buf_offsets[36]).
    return pgm_hash == 0x00000000d92266b9ULL ||
           pgm_hash == 0x000000003fe9e964ULL;
}

bool IsOpt100GpuQuickWinsShaderHash(u64 pgm_hash) noexcept {
    switch (pgm_hash) {
    case 0x0000000032e47788ULL: // ps_32e47788_atmos_fog (fused GXLightCmbAlbedo multiply)
    case 0x0000000003c8079fULL: // ps_03c8079f native alpha shadow depth
    case 0x000000009ce84451ULL: // ps_9ce84451 native alpha shadow depth
    case 0x0000000012483d6dULL: // ps_12483d6d native VSM opaque moment
    case 0x0000000095391146ULL: // ps_95391146 native VSM alpha moment
    case 0x00000000ff841760ULL: // ps_ff841760 native VSM alpha moment
        return true;
    default:
        return false;
    }
}

std::string OptBinaryName(u64 pgm_hash, size_t perm_idx, u64 spec_digest) {
    const bool hw_interp = Shader::Backend::SPIRV::HwInterpEnabled();
    const bool fast_fp = Shader::Backend::SPIRV::FastFpEnabled();
    const bool native_sh = Shader::Backend::SPIRV::NativeShadersEnabled();
    // Only shaders that actually have a native GLSL replacement differ between
    // BB_NATIVE_SHADERS=1 and BB_NATIVE_SHADERS=0. Reusing the standard opt31..39
    // cache for the other ~6,828 non-native shaders avoids re-optimizing the entire
    // 6,969-shader cache at startup whenever BB_NATIVE_SHADERS=0 is toggled.
    const bool has_native = Shader::Backend::SPIRV::HasNativeShader(pgm_hash);
    const bool use_native_prefix = native_sh || !has_native;
    const bool ltb_patched = Shader::Backend::SPIRV::IsSpvPatchedLightAccPsHash(pgm_hash);
    const char* prefix = "opt1";
    if (hw_interp) {
        if (fast_fp) {
            prefix = use_native_prefix
                         ? (has_native
                                ? (IsOpt106NativeVsEdgeStretchShaderHash(pgm_hash)
                                       ? "opt106"
                                       : (IsOpt103RtLightingShaderHash(pgm_hash)
                                              ? "opt105"
                                              : (IsOpt100GpuQuickWinsShaderHash(pgm_hash)
                                                     ? "opt100"
                                                     : (IsOpt92CubeDepthPcssShaderHash(pgm_hash)
                                                     ? "opt101"
                                                     : (IsOpt89VsmCubeSeamFixShaderHash(pgm_hash)
                                                            ? "opt89"
                                                            : (IsOpt88CsmFallbackCleanShaderHash(pgm_hash)
                                                                   ? "opt88"
                                                                   : (IsOpt85SsaoUpscaleEdgeFixShaderHash(pgm_hash)
                                                                          ? "opt85"
                                                                          : (IsOpt84PointLightRadiusClampShaderHash(pgm_hash)
                                                                                 ? "opt84"
                                                                                 : (IsOpt83XeGtaoShaderHash(pgm_hash)
                                                                                        ? "opt83"
                                                                                        : (IsOpt82BacklitShadowShaderHash(pgm_hash)
                                                                                               ? "opt82"
                                                                                               : (IsOpt81CsmBlendAndVsmClampShaderHash(pgm_hash)
                                                                                                      ? "opt81"
                                                                                                      : (IsOpt80SsrFiniteClampShaderHash(pgm_hash)
                                                                                                             ? "opt80"
                                                                                                             : (IsOpt79AmdNativeVsShaderHash(pgm_hash)
                                                                                                                    ? "opt79"
                                                                                                                    : (IsOpt78ExactBlur13ShaderHash(pgm_hash)
                                                                                                                           ? "opt78"
                                                                                                                           : "opt77"))))))))))))))
                                : (IsOpt89VsmCubeSeamFixShaderHash(pgm_hash)
                                       ? "opt89"
                                       : (IsOpt63GlowOptShaderHash(pgm_hash)
                                              ? "opt63"
                                              : (IsOpt56Pack5ShaderHash(pgm_hash)
                                                     ? "opt57"
                                                     : (IsOpt49RemasterFireShaderHash(pgm_hash)
                                                            ? "opt55"
                                                            : (IsOpt46MotBlurObjFpsShaderHash(pgm_hash)
                                                                   ? "opt48"
                                                                   : (IsOpt40RemasterSsgiShaderHash(
                                                                          pgm_hash)
                                                                          ? "opt62"
                                                                          : (IsOpt39RemasterPcssShaderHash(
                                                                                 pgm_hash)
                                                                                 ? "opt39"
                                                                                 : (IsOpt38StageC2ShaderHash(
                                                                                        pgm_hash)
                                                                                        ? "opt38"
                                                                                        : (IsOpt37StageC1ShaderHash(
                                                                                               pgm_hash)
                                                                                               ? "opt37"
                                                                                               : (IsOpt36BgraFixShaderHash(
                                                                                                      pgm_hash)
                                                                                                      ? "opt36"
                                                                                                      : (IsOpt35Phase5ShaderHash(
                                                                                                             pgm_hash)
                                                                                                             ? "opt35"
                                                                                                             : (IsOpt33Phase2ShaderHash(
                                                                                                                    pgm_hash)
                                                                                                                    ? "opt33"
                                                                                                                    : ((pgm_hash ==
                                                                                                                            0x0000000024042a9bULL ||
                                                                                                                        pgm_hash ==
                                                                                                                            0x00000000f55643deULL ||
                                                                                                                        ltb_patched)
                                                                                                                           ? "opt32"
                                                                                                                           : "opt31"))))))))))))))
                         : (ltb_patched ? "opt7_ltb2" : "opt7_nonat");
        } else {
            prefix = (native_sh && has_native)
                         ? (IsOpt103RtLightingShaderHash(pgm_hash)
                                ? "opt105_strict"
                                : (IsOpt100GpuQuickWinsShaderHash(pgm_hash)
                                       ? "opt100_strict"
                                       : (IsOpt92CubeDepthPcssShaderHash(pgm_hash)
                                       ? "opt101_strict"
                                       : (IsOpt89VsmCubeSeamFixShaderHash(pgm_hash)
                                              ? "opt89_strict"
                                              : (IsOpt88CsmFallbackCleanShaderHash(pgm_hash)
                                                     ? "opt88_strict"
                                              : (IsOpt85SsaoUpscaleEdgeFixShaderHash(pgm_hash)
                                                     ? "opt85_strict"
                                                     : (IsOpt84PointLightRadiusClampShaderHash(pgm_hash)
                                                            ? "opt84_strict"
                                                            : (IsOpt83XeGtaoShaderHash(pgm_hash)
                                                                   ? "opt83_strict"
                                                                   : (IsOpt82BacklitShadowShaderHash(pgm_hash)
                                                                          ? "opt82_strict"
                                                                          : (IsOpt81CsmBlendAndVsmClampShaderHash(pgm_hash)
                                                                                 ? "opt81_strict"
                                                                                 : (IsOpt80SsrFiniteClampShaderHash(pgm_hash)
                                                                                        ? "opt80_strict"
                                                                                        : (IsOpt79AmdNativeVsShaderHash(pgm_hash)
                                                                                               ? "opt79_strict"
                                                                                               : (IsOpt78ExactBlur13ShaderHash(pgm_hash)
                                                                                                      ? "opt78_strict"
                                                                                                      : "opt74_strict")))))))))))))
                         : (IsOpt89VsmCubeSeamFixShaderHash(pgm_hash)
                                ? "opt89_strict_nonat"
                                : (ltb_patched ? "opt4_ltb2" : "opt4_strict"));
        }
    } else if (fast_fp) {
        prefix = (native_sh && IsOpt103RtLightingShaderHash(pgm_hash))
                     ? "opt2_r27"
                     : ((native_sh && IsOpt100GpuQuickWinsShaderHash(pgm_hash))
                     ? "opt2_r24"
                     : ((native_sh && IsOpt92CubeDepthPcssShaderHash(pgm_hash))
                     ? "opt2_r23"
                     : (IsOpt89VsmCubeSeamFixShaderHash(pgm_hash)
                            ? (native_sh ? "opt2_r13" : "opt2_r13_nonat")
                            : ((native_sh && IsOpt88CsmFallbackCleanShaderHash(pgm_hash))
                                   ? "opt2_r12"
                                   : ((native_sh && IsOpt85SsaoUpscaleEdgeFixShaderHash(pgm_hash))
                                          ? "opt2_r9"
                                          : ((native_sh && IsOpt84PointLightRadiusClampShaderHash(pgm_hash))
                                                 ? "opt2_r8"
                                                 : ((native_sh && IsOpt83XeGtaoShaderHash(pgm_hash))
                                                        ? "opt2_r7"
                                                        : ((native_sh && IsOpt82BacklitShadowShaderHash(pgm_hash))
                                                               ? "opt2_r6"
                                                               : ((native_sh && IsOpt81CsmBlendAndVsmClampShaderHash(pgm_hash))
                                                                      ? "opt2_r5"
                                                                      : ((native_sh && IsOpt80SsrFiniteClampShaderHash(pgm_hash))
                                                                             ? "opt2_r4"
                                                                             : ((native_sh && IsOpt79AmdNativeVsShaderHash(pgm_hash))
                                                                                    ? "opt2_r3"
                                                                                    : (ltb_patched ? "opt2_ltb2" : "opt2_r2"))))))))))));
    } else if (native_sh && IsOpt103RtLightingShaderHash(pgm_hash)) {
        prefix = "opt1_r26";
    } else if (native_sh && IsOpt100GpuQuickWinsShaderHash(pgm_hash)) {
        prefix = "opt1_r23";
    } else if (native_sh && IsOpt92CubeDepthPcssShaderHash(pgm_hash)) {
        prefix = "opt1_r22";
    } else if (IsOpt89VsmCubeSeamFixShaderHash(pgm_hash)) {
        prefix = native_sh ? "opt1_r12" : "opt1_r12_nonat";
    } else if (native_sh && IsOpt88CsmFallbackCleanShaderHash(pgm_hash)) {
        prefix = "opt1_r11";
    } else if (native_sh && IsOpt85SsaoUpscaleEdgeFixShaderHash(pgm_hash)) {
        prefix = "opt1_r8";
    } else if (native_sh && IsOpt84PointLightRadiusClampShaderHash(pgm_hash)) {
        prefix = "opt1_r7";
    } else if (native_sh && IsOpt83XeGtaoShaderHash(pgm_hash)) {
        prefix = "opt1_r6";
    } else if (native_sh && IsOpt82BacklitShadowShaderHash(pgm_hash)) {
        prefix = "opt1_r5";
    } else if (native_sh && IsOpt81CsmBlendAndVsmClampShaderHash(pgm_hash)) {
        prefix = "opt1_r4";
    } else if (native_sh && IsOpt80SsrFiniteClampShaderHash(pgm_hash)) {
        prefix = "opt1_r3";
    } else if (native_sh && IsOpt79AmdNativeVsShaderHash(pgm_hash)) {
        prefix = "opt1_r2";
    } else if (ltb_patched) {
        prefix = "opt1_ltb2";
    }
    return fmt::format("{}_{:#018x}_{}_{:016x}", prefix, pgm_hash, perm_idx, spec_digest);
}

void OptimizeSpirvInWarmUp(std::vector<u32>& spv, u64 pgm_hash) {
#ifndef _WIN32
    // During live gameplay Linux sets mallopt(M_ARENA_MAX, 1) so guest-visible heap pointers
    // stay below 1 TiB. Running SPIRV-Tools concurrently across 12 WarmUp threads under a
    // single glibc arena causes >100x mutex thrashing; serializing only the SPIRV-Tools call
    // makes cache-miss upgrades ~5x faster while file I/O and vkCreateShaderModule stay parallel.
    static std::mutex s_linux_opt_mutex;
    std::scoped_lock lk{s_linux_opt_mutex};
#endif
    Shader::Backend::SPIRV::OptimizeSPIRV(spv, pgm_hash);
}

const char* DriverCacheBlobName() noexcept {
    if (!Shader::Backend::SPIRV::SpirvOptEnabled()) {
        return "vk_driver_cache";
    }
    const bool hw_interp = Shader::Backend::SPIRV::HwInterpEnabled();
    const bool fast_fp = Shader::Backend::SPIRV::FastFpEnabled();
    const bool native_sh = Shader::Backend::SPIRV::NativeShadersEnabled();
    if (hw_interp) {
        if (fast_fp) {
            return native_sh ? "vk_driver_cache_opt35" : "vk_driver_cache_opt6_nonat";
        }
        return "vk_driver_cache_opt3_strict";
    }
    return fast_fp ? "vk_driver_cache_opt2_r2" : "vk_driver_cache_opt1";
}

/// Pipeline entries: the disk key version, graphics (0) or compute (1), the key, support data,
/// and the exact per-stage disk `spec_digest` values bound when the PSO was compiled.
void SaveComputePipelineBlob(const ComputePipelineKey& key,
                             const ComputePipeline::SerializationSupport& sdata,
                             u64 stage_spec_digest, const std::string& name) {
    if (!Store().IsOpened()) {
        return;
    }
    Serialization::Archive ar{};
    Serialization::Writer writer{ar};
    writer.Write(PipelineStore::PipelineKeyDiskVersion);
    writer.Write(u32{1});
    key.Serialize(ar);
    sdata.Serialize(ar);
    writer.Write(stage_spec_digest);
    Store().Save(BbCache::BlobType::PipelineKey, name, ar.TakeOff());
}

void SaveGraphicsPipelineBlob(const GraphicsPipelineKey& key,
                              const GraphicsPipeline::SerializationSupport& sdata,
                              const std::array<u64, MaxShaderStages>& stage_spec_digests,
                              const std::string& name) {
    if (!Store().IsOpened()) {
        return;
    }
    Serialization::Archive ar{};
    Serialization::Writer writer{ar};
    writer.Write(PipelineStore::PipelineKeyDiskVersion);
    writer.Write(u32{0});
    key.Serialize(ar);
    sdata.Serialize(ar);
    for (u32 s = 0; s < MaxShaderStages; ++s) {
        writer.Write(stage_spec_digests[s]);
    }
    Store().Save(BbCache::BlobType::PipelineKey, name, ar.TakeOff());
}

/// A permutation's metadata. False when it is from another build or its embedded disk
/// `spec_digest` disagrees with the deserialized `(info, spec)` payload.
bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64& spec_digest,
                    const Shader::Profile& profile) {
    Serialization::Reader reader{ar};
    u32 meta_version{}, binary_version{};
    reader.Read(meta_version);
    if (meta_version != PipelineStore::ShaderMetaDiskVersion) {
        return false;
    }
    reader.Read(binary_version);
    if (binary_version != PipelineStore::ShaderBinaryVersion) {
        return false;
    }
    u64 perm_hash{};
    reader.Read(perm_hash);
    reader.Read(perm_idx);
    u64 stored_digest{};
    reader.Read(stored_digest);
    spec.Deserialize(ar);
    info.Deserialize(ar);
    spec.info = &info;
    spec.NormalizeUnboundDefaults(profile);
    const u64 computed_digest = PipelineStore::ComputeDiskStageDigest(info, spec, profile);
    if (stored_digest == 0ULL || stored_digest != computed_digest) {
        return false;
    }
    spec_digest = computed_digest;
    return true;
}

// Verify a cached `vs.motion_vectors` SPIR-V module uses the session-independent Set 1
// (`DescriptorSet 1`) UBO for motion buffer addresses instead of legacy hardcoded BDA literals.
bool IsMotionVsSet1UboSpv(std::span<const u32> spv) noexcept {
    constexpr u32 kMagic = 0x07230203u;
    constexpr u32 kOpFunction = 54u;
    constexpr u32 kOpDecorate = 71u;
    constexpr u32 kDecoDescriptorSet = 34u;
    if (spv.size() < 5u || spv[0] != kMagic) {
        return false;
    }
    for (size_t pos = 5u; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0u || pos + wc > spv.size() || op == kOpFunction) {
            break;
        }
        if (op == kOpDecorate && wc == 4u && spv[pos + 2] == kDecoDescriptorSet &&
            spv[pos + 3] == 1u) {
            return true;
        }
        pos += wc;
    }
    return false;
}

// Verify a cached `fs.motion_vectors` SPIR-V module writes the packed RG32UI (`uvec2`)
// format to `Location MotionVectors::Output` (slot 7) instead of legacy `vec4` (`RGBA32F`).
bool IsMotionFsRg32uiSpv(std::span<const u32> spv) noexcept {
    constexpr u32 kMagic = 0x07230203u;
    constexpr u32 kOpTypeInt = 21u;
    constexpr u32 kOpTypeVector = 23u;
    constexpr u32 kOpTypePointer = 32u;
    constexpr u32 kOpFunction = 54u;
    constexpr u32 kOpVariable = 59u;
    constexpr u32 kOpDecorate = 71u;
    constexpr u32 kDecoLocation = 30u;
    constexpr u32 kStorageOutput = 3u;
    if (spv.size() < 5u || spv[0] != kMagic) {
        return false;
    }
    const u32 bound = spv[3];
    if (bound == 0u || bound > 2'000'000u) {
        return false;
    }
    std::vector<u8> is_u32_ty(bound, 0u);
    std::vector<u8> is_uvec2_ty(bound, 0u);
    std::vector<u32> ptr_pointee(bound, 0u);
    std::vector<u8> has_loc(bound, 0u);
    std::vector<u32> loc(bound, 0u);
    for (size_t pos = 5u; pos < spv.size();) {
        const u32 wc = spv[pos] >> 16;
        const u32 op = spv[pos] & 0xFFFFu;
        if (wc == 0u || pos + wc > spv.size() || op == kOpFunction) {
            break;
        }
        const u32* w = &spv[pos];
        if (op == kOpDecorate && wc == 4u && w[1] < bound && w[2] == kDecoLocation) {
            has_loc[w[1]] = 1u;
            loc[w[1]] = w[3];
        } else if (op == kOpTypeInt && wc == 4u && w[1] < bound && w[2] == 32u && w[3] == 0u) {
            is_u32_ty[w[1]] = 1u;
        } else if (op == kOpTypeVector && wc == 4u && w[1] < bound && w[2] < bound &&
                   is_u32_ty[w[2]] && w[3] == 2u) {
            is_uvec2_ty[w[1]] = 1u;
        } else if (op == kOpTypePointer && wc == 4u && w[1] < bound && w[2] == kStorageOutput) {
            ptr_pointee[w[1]] = w[3];
        } else if (op == kOpVariable && wc >= 4u && w[1] < bound && w[2] < bound &&
                   w[3] == kStorageOutput) {
            if (has_loc[w[2]] && loc[w[2]] == Shader::MotionVectors::Output) {
                const u32 pointee = ptr_pointee[w[1]];
                return pointee < bound && is_uvec2_ty[pointee] != 0u;
            }
        }
        pos += wc;
    }
    return false;
}

} // namespace

namespace PipelineStore {

u64 ComputeDiskStageDigest(const Shader::Info& info, const Shader::StageSpecialization& spec,
                           const Shader::Profile& profile) {
    Shader::StageSpecialization norm = spec;
    norm.info = &info;
    norm.NormalizeUnboundDefaults(profile);
    Serialization::Archive ar{};
    Serialization::Writer writer{ar};
    writer.Write(info.pgm_hash);
    writer.Write(static_cast<u8>(info.hw_stage));
    writer.Write(static_cast<u8>(info.sw_stage));
    writer.Write(static_cast<u8>(info.uses_paged_buffers ? 1u : 0u));
    // Version-tag GDS stages so previously cached shaders compiled before DataAppend/DataConsume
    // side-effect preservation (DCE fix for Issue #102) recompile automatically (~8 shaders)
    // without invalidating the rest of the 4,400+ shader cache.
    const bool uses_gds = std::ranges::any_of(info.buffers, [](const auto& b) {
        return b.buffer_type == Shader::BufferType::GdsBuffer;
    });
    if (uses_gds) {
        writer.Write(static_cast<u8>(0xA2u));
    }
    // Fold non-default shader-codegen debug toggles into the disk stage digest only for affected
    // stages so toggling BB_GDS_SUBGROUP=0 / BB_EARLY_FRAGMENT_TESTS=0 / BB_VS_INVARIANT=0
    // recompiles cleanly without disturbing or auto-healing the normal default cache.
    static const u8 codegen_override_mask = []() noexcept -> u8 {
        u8 m = 0u;
        if (const char* e = std::getenv("BB_GDS_SUBGROUP"); e && e[0] == '0') m |= 1u;
        if (const char* e = std::getenv("BB_EARLY_FRAGMENT_TESTS"); e && e[0] == '0') m |= 2u;
        if (const char* e = std::getenv("BB_VS_INVARIANT"); e && e[0] == '0') m |= 4u;
        return m;
    }();
    u8 stage_override_mask = 0u;
    if ((codegen_override_mask & 1u) != 0u && uses_gds) {
        stage_override_mask |= 1u;
    }
    if ((codegen_override_mask & 2u) != 0u && info.sw_stage == Shader::SwStage::Fragment) {
        stage_override_mask |= 2u;
    }
    if ((codegen_override_mask & 4u) != 0u &&
        (info.sw_stage == Shader::SwStage::Vertex ||
         info.sw_stage == Shader::SwStage::TessellationEval ||
         info.sw_stage == Shader::SwStage::Geometry)) {
        stage_override_mask |= 4u;
    }
    if (stage_override_mask != 0u) {
        writer.Write(stage_override_mask);
    }
    norm.Serialize(ar);
    const auto bytes = ar.TakeOff();
    u64 h = 14695981039346656037ULL;
    for (const u8 b : bytes) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    return (h != 0ULL) ? h : 1ULL;
}

void SaveCompute(const ComputePipelineKey& key, const ComputePipeline::SerializationSupport& sdata,
                 u64 stage_spec_digest, bool capture_recipe) {
    if (Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u) {
        return;
    }
    SaveComputePipelineBlob(key, sdata, stage_spec_digest, fmt::format("c_{:#018x}", key.value));
    if (capture_recipe) {
        RecipeCatalog::Get().CaptureComputePsoIfUnknown(key);
    }
}

void SaveGraphics(const GraphicsPipelineKey& key, u64 hash,
                  const GraphicsPipeline::SerializationSupport& sdata,
                  const std::array<u64, MaxShaderStages>& stage_spec_digests, bool capture_recipe) {
    if (Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u) {
        return;
    }
    SaveGraphicsPipelineBlob(key, sdata, stage_spec_digests, fmt::format("g_{:#018x}", hash));
    if (capture_recipe) {
        RecipeCatalog::Get().CaptureGraphicsPsoIfUnknown(key, hash, sdata);
    }
}

void SaveShaderMeta(const Shader::Info& info, const Shader::StageSpecialization& spec,
                    u64 perm_hash, size_t perm_idx, u64 spec_digest, bool capture_recipe) {
    if (!Store().IsOpened() || Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u) {
        return;
    }
    Serialization::Archive ar;
    Serialization::Writer writer{ar};
    writer.Write(ShaderMetaDiskVersion);
    writer.Write(ShaderBinaryVersion);
    writer.Write(perm_hash);
    writer.Write(perm_idx);
    writer.Write(spec_digest);
    spec.Serialize(ar);
    info.Serialize(ar);
    Store().Save(BbCache::BlobType::ShaderMeta, MetaName(perm_hash), ar.TakeOff());
    if (capture_recipe) {
        RecipeCatalog::Get().CaptureStageIfUnknown(info, spec, perm_hash, perm_idx);
    }
}

void SaveShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx, u64 spec_digest) {
    if (!Store().IsOpened() || Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u) {
        return;
    }
    Store().Save(BbCache::BlobType::ShaderBinary, BinaryName(pgm_hash, perm_idx, spec_digest),
                 std::move(spv));
}

void SaveOptShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx, u64 spec_digest) {
    if (!Store().IsOpened() || Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u ||
        ((!Shader::Backend::SPIRV::NativeShadersEnabled() ||
          Shader::Backend::SPIRV::NativeShadersCustomRange()) &&
         Shader::Backend::SPIRV::HasNativeShader(pgm_hash))) {
        return;
    }
    Store().Save(BbCache::BlobType::ShaderBinary, OptBinaryName(pgm_hash, perm_idx, spec_digest),
                 std::move(spv));
}

void ScanSpirvInterfaceLocations(std::span<const u32> spv, u64& in_mask, u64& out_mask,
                                 bool* out_has_cldist, bool* out_uses_set1) noexcept {
    in_mask = 0;
    out_mask = 0;
    if (out_has_cldist) {
        *out_has_cldist = false;
    }
    if (out_uses_set1) {
        *out_uses_set1 = false;
    }
    if (spv.size() < 5 || spv[0] != 0x07230203u) {
        return;
    }
    boost::container::small_vector<u32, 32> entry_vars;
    boost::container::small_vector<std::pair<u32, u32>, 32> var_locs;
    boost::container::small_vector<std::pair<u32, u32>, 32> var_scs;
    boost::container::small_vector<u32, 4> cldist_ids;
    size_t i = 5;
    while (i < spv.size()) {
        const u32 hdr = spv[i];
        const u32 op = hdr & 0xFFFFu;
        const u32 wc = hdr >> 16;
        if (wc == 0 || i + wc > spv.size()) {
            break;
        }
        if (op == 54u) { // OpFunction: header & declarations complete
            break;
        }
        if (op == 5u && wc >= 5u && out_has_cldist) { // OpName
            const char* name = reinterpret_cast<const char*>(&spv[i + 2]);
            if (std::strncmp(name, "cldist_attr", 11) == 0) {
                cldist_ids.push_back(spv[i + 1]);
            }
        } else if (op == 15u && wc >= 4u) { // OpEntryPoint
            size_t j = i + 3;
            while (j < i + wc) {
                const u32 w = spv[j++];
                if ((w & 0xFFu) == 0u || ((w >> 8) & 0xFFu) == 0u || ((w >> 16) & 0xFFu) == 0u ||
                    ((w >> 24) & 0xFFu) == 0u) {
                    break;
                }
            }
            for (size_t k = j; k < i + wc; ++k) {
                entry_vars.push_back(spv[k]);
            }
        } else if (op == 71u && wc >= 4u && spv[i + 2] == 30u) { // OpDecorate Location
            var_locs.emplace_back(spv[i + 1], spv[i + 3]);
        } else if (op == 71u && wc == 4u && spv[i + 2] == 34u && spv[i + 3] == 1u &&
                   out_uses_set1) { // OpDecorate DescriptorSet 1 (ObjectMotion UBO)
            *out_uses_set1 = true;
        } else if (op == 59u && wc >= 4u && (spv[i + 3] == 1u || spv[i + 3] == 3u)) {
            // OpVariable Input(1) / Output(3)
            var_scs.emplace_back(spv[i + 2], spv[i + 3]);
        }
        i += wc;
    }
    for (const u32 vid : entry_vars) {
        if (out_has_cldist && !*out_has_cldist) {
            for (const u32 cid : cldist_ids) {
                if (cid == vid) {
                    *out_has_cldist = true;
                    break;
                }
            }
        }
        u32 loc = 64u;
        for (const auto& [id, l] : var_locs) {
            if (id == vid) {
                loc = l;
                break;
            }
        }
        if (loc >= 64u) {
            continue;
        }
        for (const auto& [id, sc] : var_scs) {
            if (id == vid) {
                if (sc == 1u) {
                    in_mask |= (1ULL << loc);
                } else if (sc == 3u) {
                    out_mask |= (1ULL << loc);
                }
                break;
            }
        }
    }
}

} // namespace PipelineStore

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer{ar}.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader{ar}.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive&) const {}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive&) {
    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer{ar}.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader{ar}.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer writer{ar};
    writer.Write(&vertex_attributes, sizeof(vertex_attributes));
    writer.Write(&vertex_bindings, sizeof(vertex_bindings));
    writer.Write(&divisors, sizeof(divisors));
    writer.Write(multisampling);
    writer.Write(tcs);
    writer.Write(tes);
    writer.Write(fragment);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader reader{ar};
    reader.Read(&vertex_attributes, sizeof(vertex_attributes));
    reader.Read(&vertex_bindings, sizeof(vertex_bindings));
    reader.Read(&divisors, sizeof(divisors));
    reader.Read(multisampling);
    reader.Read(tcs);
    reader.Read(tes);
    // The clip distance discard shader is stored since 2026-10-13; older entries end before it
    // (their pipelines are recreated without it, as they were before).
    if (!ar.IsEoS()) {
        reader.Read(fragment);
    }
    return true;
}

bool PipelineCache::InitDriverPipelineCache(bool load_from_store, size_t* loaded_bytes) {
    if (loaded_bytes) {
        *loaded_bytes = 0;
    }
    if (load_from_store && Store().IsOpened()) {
        std::vector<u8> driver_blob;
        Store().Load(BbCache::BlobType::ShaderProfile, DriverCacheBlobName(), driver_blob);
        if (driver_blob.size() >= sizeof(VkPipelineCacheHeaderVersionOne)) {
            VkPipelineCacheHeaderVersionOne hdr{};
            std::memcpy(&hdr, driver_blob.data(), sizeof(hdr));
            const auto props = instance.GetPhysicalDevice().getProperties();
            const bool valid =
                hdr.headerSize >= sizeof(VkPipelineCacheHeaderVersionOne) &&
                hdr.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                hdr.vendorID == props.vendorID &&
                hdr.deviceID == props.deviceID &&
                std::memcmp(hdr.pipelineCacheUUID, props.pipelineCacheUUID.data(), VK_UUID_SIZE) ==
                    0;
            if (valid) {
                auto [res, cache] = instance.GetDevice().createPipelineCacheUnique({
                    .initialDataSize = driver_blob.size(),
                    .pInitialData = driver_blob.data(),
                });
                if (res == vk::Result::eSuccess) {
                    std::scoped_lock lk{driver_cache_save_mutex};
                    pipeline_cache = std::move(cache);
                    raw_driver_cache.store(static_cast<VkPipelineCache>(*pipeline_cache),
                                           std::memory_order_release);
                    if (loaded_bytes) {
                        *loaded_bytes = driver_blob.size();
                    }
                    return true;
                }
                LOG_WARNING(Render_Vulkan,
                            "Driver rejected persisted VkPipelineCache ({}), creating fresh cache",
                            vk::to_string(res));
            } else {
                LOG_INFO(Render_Vulkan,
                         "Persisted VkPipelineCache UUID/device mismatch, recreating driver cache");
            }
        }
    }
    auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique({});
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    {
        std::scoped_lock lk{driver_cache_save_mutex};
        pipeline_cache = std::move(cache);
        raw_driver_cache.store(static_cast<VkPipelineCache>(*pipeline_cache),
                               std::memory_order_release);
    }
    return false;
}

bool PipelineCache::AllowBackgroundDriverCacheSave() const noexcept {
    // Intel's Windows Vulkan driver (`igvk64.dll`, Xe / Arc / Lunar Lake) has a thread-safety
    // crash in `vkGetPipelineCacheData()` (`+0x398` null deref) whenever another thread
    // concurrently compiles pipelines into the same `VkPipelineCache`, and its cache blob can
    // exceed 500 MiB. Defer driver cache saves strictly to clean shutdown (`Sync()` / destructor)
    // once all compiler & prewarm threads are idle.
    if (instance.GetDriverID() == vk::DriverId::eIntelProprietaryWindows) {
        return false;
    }
#ifdef _WIN32
    if (instance.GetVendorID() == 0x8086u) {
        return false;
    }
#endif
    return true;
}

void PipelineCache::SaveDriverPipelineCache() {
    std::scoped_lock lk{driver_cache_save_mutex};
    if (!pipeline_cache || !Store().IsOpened() ||
        Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u) {
        return;
    }
    // Clear dirty before reading the driver cache so any new PSO compiled concurrently on
    // another thread re-marks it dirty for the next periodic flush or shutdown Sync().
    driver_cache_dirty.store(false, std::memory_order_relaxed);
    auto [res, bytes] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
    if (res == vk::Result::eSuccess && bytes.size() >= sizeof(VkPipelineCacheHeaderVersionOne)) {
        Store().Save(BbCache::BlobType::ShaderProfile, DriverCacheBlobName(), std::move(bytes));
        last_driver_cache_save_sec = static_cast<u32>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
}

void PipelineCache::NoteDriverPipelineCacheDirty() {
    if (Shader::Backend::SPIRV::NativeShaderBisectEpoch() != 0u) {
        return;
    }
    driver_cache_dirty.store(true, std::memory_order_relaxed);
    if (!Store().IsOpened() || !AllowBackgroundDriverCacheSave() ||
        driver_cache_save_inflight.load(std::memory_order_acquire)) {
        return;
    }
    const auto now_sec = static_cast<u32>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    // During active gameplay, widen the heavy 15-60 MiB vkGetPipelineCacheData snapshot interval
    // to 300 s (still flushing after 30 s during loading bursts and unconditionally on shutdown
    // Sync()) so driver-lock cache snapshots never cause periodic 30-second gameplay spikes.
    const u32 interval_sec = BbStats::loading_burst.load(std::memory_order_relaxed) ? 30u : 300u;
    if (now_sec - last_driver_cache_save_sec < interval_sec) {
        return;
    }
    if (driver_cache_save_inflight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    last_driver_cache_save_sec = now_sec;
    if (driver_cache_save_thread.joinable()) {
        driver_cache_save_thread.join();
    }
    driver_cache_save_thread = std::thread([this]() {
        Common::SetCurrentThreadName("bb:DrvCacheSave");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        SaveDriverPipelineCache();
        driver_cache_save_inflight.store(false, std::memory_order_release);
    });
}

std::string PipelineCache::DescribePrewarmStatus() const {
    if (prewarm_done.load(std::memory_order_acquire)) {
        return {};
    }
    static constexpr const char* kPhaseNames[] = {
        "init",      "scan",       "keys",         "stages",
        "psos",      "standalone", "driver_save",  "autobake_init",
        "done",
    };
    const u32 phase = prewarm_phase.load(std::memory_order_acquire);
    const char* name = phase < std::size(kPhaseNames) ? kPhaseNames[phase] : "?";
    const u32 done = prewarm_done_items.load(std::memory_order_relaxed);
    const u32 total = prewarm_total_items.load(std::memory_order_relaxed);
    const u32 tid = prewarm_tid.load(std::memory_order_acquire);
    const u64 start_ns = prewarm_start_ns.load(std::memory_order_relaxed);
    const u64 now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const double elapsed_s =
        (start_ns != 0 && now_ns >= start_ns) ? double(now_ns - start_ns) / 1e9 : 0.0;
    return fmt::format("  prewarm status: active (tid={}, phase={} [{}], {}/{}, elapsed {:.2f} s)\n",
                       tid, phase, name, done, total, elapsed_s);
}

namespace {
/// The cache's header: a tag and the versions; the device profile follows.
constexpr std::array<u32, 4> CacheVersions{0x42425043u, PipelineStore::ShaderBinaryVersion,
                                           PipelineStore::ShaderMetaDiskVersion,
                                           PipelineStore::PipelineKeyDiskVersion};
constexpr size_t HeaderSize = sizeof(CacheVersions);

struct PreloadComputeItem {
    ComputePipelineKey key{};
    ComputePipeline::SerializationSupport sdata{};
    u64 stage_spec_digest = 0;
    const Shader::Info* info = nullptr;
    vk::ShaderModule module{};
    u16 pure_cube_sampler_mask = 0u;
    std::unique_ptr<ComputePipeline> built;
};

struct PreloadGraphicsItem {
    GraphicsPipelineKey key{};
    GraphicsPipeline::SerializationSupport sdata{};
    std::array<u64, MaxShaderStages> stage_spec_digests{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::array<u16, MaxShaderStages> stage_pure_cube_masks{};
    std::unique_ptr<GraphicsPipeline> built;
};

bool ParseHexFilenameStem(const std::filesystem::path& path, u64& out_hash) noexcept {
    const std::string stem = path.stem().string();
    if (stem.size() != 18 || stem[0] != '0' || (stem[1] != 'x' && stem[1] != 'X')) {
        return false;
    }
    u64 val = 0;
    for (size_t i = 2; i < 18; ++i) {
        const char c = stem[i];
        u64 digit = 0;
        if (c >= '0' && c <= '9') {
            digit = static_cast<u64>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<u64>(10 + (c - 'a'));
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<u64>(10 + (c - 'A'));
        } else {
            return false;
        }
        val = (val << 4) | digit;
    }
    out_hash = val;
    return true;
}
} // namespace

void PipelineCache::SaveProfile() {
    std::vector<u8> data(HeaderSize + sizeof(profile));
    std::memcpy(data.data(), CacheVersions.data(), HeaderSize);
    std::memcpy(data.data() + HeaderSize, &profile, sizeof(profile));
    Store().Save(BbCache::BlobType::ShaderProfile, "profile", std::move(data));
}

namespace {

constexpr u32 BootBakeStampMagic = 0x42424B53u; // "BBKS"
constexpr u32 BootBakeStampVersion = 2u;
constexpr u32 BootBakeMinPrograms = 5500u;

struct BootBakeStamp {
    u32 magic = BootBakeStampMagic;
    u32 stamp_version = BootBakeStampVersion;
    std::array<u32, 4> cache_versions{};
    u32 vendor_id = 0;
    u32 device_id = 0;
    u8 pipeline_cache_uuid[VK_UUID_SIZE]{};
    u64 driver_cache_name_hash = 0;
    u32 recipe_stages = 0;
    u32 recipe_gfx_psos = 0;
    u32 recipe_cs_psos = 0;
    u32 baked_programs = 0;
    u32 baked_gfx_psos = 0;
    u32 shader_opt_revision = PipelineStore::ShaderOptDiskRevision;
    u64 recipe_catalog_size = 0;
};
static_assert(std::is_trivially_copyable_v<BootBakeStamp>);

u64 HashAsciiFnv1a(const char* s) noexcept {
    u64 h = 14695981039346656037ULL;
    for (; s && *s; ++s) {
        h ^= static_cast<u8>(*s);
        h *= 1099511628211ULL;
    }
    return h;
}

u64 RecipeCatalogFileSize() noexcept {
    const auto& p = RecipeCatalog::Get().CatalogPath();
    if (p.empty()) {
        return 0;
    }
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    return ec ? 0u : static_cast<u64>(sz);
}

BootBakeStamp BuildExpectedBootBakeStamp(const Instance& instance, u32 baked_programs,
                                         u32 baked_gfx_psos) {
    const auto props = instance.GetPhysicalDevice().getProperties();
    const auto& cat = RecipeCatalog::Get();
    BootBakeStamp stamp{};
    stamp.cache_versions = CacheVersions;
    stamp.vendor_id = props.vendorID;
    stamp.device_id = props.deviceID;
    std::memcpy(stamp.pipeline_cache_uuid, props.pipelineCacheUUID.data(), VK_UUID_SIZE);
    stamp.driver_cache_name_hash = HashAsciiFnv1a(DriverCacheBlobName());
    stamp.recipe_stages = static_cast<u32>(cat.GetStageRecipes().size());
    stamp.recipe_gfx_psos = static_cast<u32>(cat.GetGraphicsPsoRecipes().size());
    stamp.recipe_cs_psos = static_cast<u32>(cat.GetComputePsoRecipes().size());
    stamp.baked_programs = baked_programs;
    stamp.baked_gfx_psos = baked_gfx_psos;
    stamp.shader_opt_revision = PipelineStore::ShaderOptDiskRevision;
    stamp.recipe_catalog_size = RecipeCatalogFileSize();
    return stamp;
}

} // namespace

bool PipelineCache::HasValidBootBakeStamp() const {
    Store().Open();
    if (!Store().IsOpened()) {
        return false;
    }
    RecipeCatalog::Get().Initialize();

    // 1. Verify persisted profile header & Shader::Profile match this build/device.
    std::vector<u8> prof_blob;
    Store().Load(BbCache::BlobType::ShaderProfile, "profile", prof_blob);
    if (prof_blob.size() != HeaderSize + sizeof(Shader::Profile) ||
        std::memcmp(prof_blob.data(), CacheVersions.data(), HeaderSize) != 0) {
        return false;
    }
    Shader::Profile cached_prof{};
    std::memcpy(&cached_prof, prof_blob.data() + HeaderSize, sizeof(cached_prof));
    if (!(cached_prof == profile)) {
        return false;
    }

    // 2. Verify driver VkPipelineCache exists and its UUID matches the current GPU driver.
    std::vector<u8> drv_blob;
    Store().Load(BbCache::BlobType::ShaderProfile, DriverCacheBlobName(), drv_blob);
    if (drv_blob.size() < sizeof(VkPipelineCacheHeaderVersionOne)) {
        return false;
    }
    VkPipelineCacheHeaderVersionOne hdr{};
    std::memcpy(&hdr, drv_blob.data(), sizeof(hdr));
    const auto props = instance.GetPhysicalDevice().getProperties();
    const bool drv_ok =
        hdr.headerSize >= sizeof(VkPipelineCacheHeaderVersionOne) &&
        hdr.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
        hdr.vendorID == props.vendorID &&
        hdr.deviceID == props.deviceID &&
        std::memcmp(hdr.pipelineCacheUUID, props.pipelineCacheUUID.data(), VK_UUID_SIZE) == 0;
    if (!drv_ok) {
        return false;
    }

    // 3. Verify BootBakeStamp matches current GPU/driver, cache versions, and shipped recipes.
    std::vector<u8> stamp_blob;
    Store().Load(BbCache::BlobType::ShaderProfile, "boot_bake_stamp", stamp_blob);
    if (stamp_blob.size() != sizeof(BootBakeStamp)) {
        return false;
    }
    BootBakeStamp on_disk{};
    std::memcpy(&on_disk, stamp_blob.data(), sizeof(on_disk));
    const BootBakeStamp expected = BuildExpectedBootBakeStamp(instance, 0u, 0u);
    return on_disk.magic == expected.magic &&
           on_disk.stamp_version == expected.stamp_version &&
           on_disk.cache_versions == expected.cache_versions &&
           on_disk.vendor_id == expected.vendor_id &&
           on_disk.device_id == expected.device_id &&
           std::memcmp(on_disk.pipeline_cache_uuid, expected.pipeline_cache_uuid, VK_UUID_SIZE) ==
               0 &&
           on_disk.driver_cache_name_hash == expected.driver_cache_name_hash &&
           on_disk.recipe_stages == expected.recipe_stages &&
           on_disk.recipe_gfx_psos == expected.recipe_gfx_psos &&
           on_disk.recipe_cs_psos == expected.recipe_cs_psos &&
           on_disk.shader_opt_revision == expected.shader_opt_revision &&
           on_disk.recipe_catalog_size == expected.recipe_catalog_size &&
           on_disk.baked_programs >= BootBakeMinPrograms;
}

void PipelineCache::SaveBootBakeStamp() const {
    if (!Store().IsOpened()) {
        return;
    }
    size_t gfx_count = 0;
    {
        std::shared_lock gr_lk{graphics_pipelines_mutex};
        gfx_count = graphics_pipelines.size();
    }
    const BootBakeStamp stamp = BuildExpectedBootBakeStamp(
        instance, static_cast<u32>(program_cache.size()), static_cast<u32>(gfx_count));
    std::vector<u8> bytes(sizeof(stamp));
    std::memcpy(bytes.data(), &stamp, sizeof(stamp));
    Store().Save(BbCache::BlobType::ShaderProfile, "boot_bake_stamp", std::move(bytes));
}

void PipelineCache::DropPreloaded() {
    // Modules of a damaged entry may sit in programs that later lookups would reuse: nothing
    // preloaded is kept.
    InvalidateFastSelect();
    {
        std::unique_lock gr_lk{graphics_pipelines_mutex};
        graphics_pipelines.clear();
    }
    compute_pipelines.clear();
    std::unordered_set<VkShaderModule> modules;
    for (const auto& [_, program] : program_cache) {
        if (!program) {
            continue;
        }
        for (const auto& permutation : program->modules) {
            if (permutation.module) {
                modules.insert(VkShaderModule(permutation.module));
            }
        }
    }
    for (const VkShaderModule module : modules) {
        instance.GetDevice().destroyShaderModule(vk::ShaderModule{module});
    }
    program_cache.clear();
    DirectShaders::ClearCachedPrograms();
}

void PipelineCache::WarmUp() {
    struct PrewarmOverlayGuard {
        ~PrewarmOverlayGuard() {
            BbStats::shader_prewarm_active.store(false, std::memory_order_release);
        }
    } prewarm_overlay_guard{};

    const auto t0 = std::chrono::steady_clock::now();
    prewarm_start_ns.store(
        static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t0.time_since_epoch()).count()),
        std::memory_order_relaxed);
    prewarm_phase.store(0u, std::memory_order_release);
    prewarm_done_items.store(0u, std::memory_order_relaxed);
    prewarm_total_items.store(0u, std::memory_order_relaxed);

    auto run_post_warmup = [&]() {
        if (post_warmup_cb && !prewarm_cancel.load(std::memory_order_acquire)) {
            post_warmup_cb();
        }
    };

    DirectShaders::InitializeManifestLibrary();
    RecipeCatalog::Get().Initialize();
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        InitDriverPipelineCache(false);
        run_post_warmup();
        return;
    }
    Store().Open();
    const auto rebuild = [&] {
        InitDriverPipelineCache(false);
        Store().Clear();
        Store().FinishPreload();
        SaveProfile();
        run_post_warmup();
    };

    std::vector<u8> header{};
    Store().Load(BbCache::BlobType::ShaderProfile, "profile", header);
    if (header.empty()) {
        rebuild();
        return;
    }
    bool compatible = header.size() == HeaderSize + sizeof(Shader::Profile) &&
                      std::memcmp(header.data(), CacheVersions.data(), HeaderSize) == 0;
    if (compatible) {
        Shader::Profile cached{};
        std::memcpy(&cached, header.data() + HeaderSize, sizeof(cached));
        compatible = cached == profile;
    }
    if (!compatible) {
        LOG_WARNING(Render,
                    "Pipeline cache isn't compatible with current compiler/system: rebuilding it");
        rebuild();
        return;
    }

    size_t loaded_driver_bytes = 0;
    const bool had_driver_cache = InitDriverPipelineCache(true, &loaded_driver_bytes);

    const u32 hw_threads = std::max(1u, std::thread::hardware_concurrency());
    const u32 io_workers = std::clamp(hw_threads, 2u, 12u);

    // Phase 1: Single-pass directory scan for `.key` and `.meta` paths.
    const auto t_scan0 = std::chrono::steady_clock::now();
    prewarm_phase.store(1u, std::memory_order_release);
    std::vector<std::filesystem::path> key_files;
    std::vector<std::filesystem::path> meta_files;
    Store().ListWarmUpFiles(key_files, meta_files);
    const double scan_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_scan0)
            .count();

    // Phase 1A: Parallel read & deserialization of all `.key` files across `io_workers` threads.
    // Eliminates the Windows NTFS / Defender single-thread sequential open bottleneck.
    const auto t_key0 = std::chrono::steady_clock::now();
    prewarm_phase.store(2u, std::memory_order_release);
    prewarm_done_items.store(0u, std::memory_order_relaxed);
    prewarm_total_items.store(static_cast<u32>(key_files.size()), std::memory_order_relaxed);

    struct ParsedKeyEntry {
        bool valid = false;
        bool is_compute = false;
        ComputePipelineKey cs_key{};
        ComputePipeline::SerializationSupport cs_sdata{};
        u64 cs_stage_digest = 0;
        GraphicsPipelineKey gfx_key{};
        GraphicsPipeline::SerializationSupport gfx_sdata{};
        std::array<u64, MaxShaderStages> gfx_stage_digests{};
    };
    std::vector<ParsedKeyEntry> parsed_keys(key_files.size());
    std::atomic<u32> num_total_atomic{0};
    std::atomic<u32> num_damaged_atomic{0};
    {
        std::atomic<size_t> next_key{0};
        const auto key_worker = [&] {
            for (;;) {
                const size_t idx = next_key.fetch_add(1, std::memory_order_relaxed);
                if (idx >= key_files.size()) {
                    return;
                }
                std::vector<u8> data;
                if (!BbCache::BlobStore::LoadFile(key_files[idx], data)) {
                    prewarm_done_items.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                num_total_atomic.fetch_add(1, std::memory_order_relaxed);
                try {
                    Serialization::Archive ar{std::move(data)};
                    Serialization::Reader reader{ar};
                    u32 version{}, is_compute{};
                    reader.Read(version);
                    if (version == PipelineStore::PipelineKeyDiskVersion) {
                        reader.Read(is_compute);
                        auto& out = parsed_keys[idx];
                        out.is_compute = (is_compute != 0);
                        if (is_compute) {
                            out.cs_key.Deserialize(ar);
                            out.cs_sdata.Deserialize(ar);
                            reader.Read(out.cs_stage_digest);
                        } else {
                            out.gfx_key.Deserialize(ar);
                            out.gfx_sdata.Deserialize(ar);
                            for (u32 s = 0; s < MaxShaderStages; ++s) {
                                reader.Read(out.gfx_stage_digests[s]);
                            }
                        }
                        out.valid = true;
                    }
                } catch (const std::exception& e) {
                    if (num_damaged_atomic.fetch_add(1, std::memory_order_relaxed) == 0) {
                        LOG_WARNING(Render, "Pipeline cache: damaged entry ({})", e.what());
                    }
                }
                prewarm_done_items.fetch_add(1, std::memory_order_relaxed);
            }
        };
        const u32 key_threads =
            key_files.size() < 16 ? 1u : std::min<u32>(io_workers, u32(key_files.size()));
        if (key_threads <= 1) {
            key_worker();
        } else {
            std::vector<std::thread> kw;
            kw.reserve(key_threads);
            for (u32 t = 0; t < key_threads; ++t) {
                kw.emplace_back(key_worker);
            }
            for (auto& w : kw) {
                w.join();
            }
        }
    }
    const u32 num_total = num_total_atomic.load(std::memory_order_relaxed);
    if (const u32 damaged = num_damaged_atomic.load(std::memory_order_relaxed); damaged != 0) {
        LOG_WARNING(Render, "Pipeline cache: {} damaged entries, rebuilding it", damaged);
        DropPreloaded();
        rebuild();
        return;
    }

    // Deduplicate pipeline keys and collect every unique referenced stage perm_hash once
    // (cuts ~4,200 redundant `.meta` disk opens down to ~1,800 unique stage loads).
    std::vector<PreloadComputeItem> raw_compute_items;
    std::vector<PreloadGraphicsItem> raw_graphics_items;
    std::unordered_set<ComputePipelineKey> seen_compute;
    std::unordered_set<GraphicsPipelineKey> seen_graphics;
    std::unordered_set<u64> needed_stage_set;
    std::vector<u64> unique_stage_hashes;
    raw_compute_items.reserve(128);
    raw_graphics_items.reserve(parsed_keys.size());
    needed_stage_set.reserve(parsed_keys.size() * 2 + 64);
    unique_stage_hashes.reserve(parsed_keys.size() * 2 + 64);

    for (auto& entry : parsed_keys) {
        if (!entry.valid) {
            continue;
        }
        if (entry.is_compute) {
            if (seen_compute.insert(entry.cs_key).second) {
                if (needed_stage_set.insert(entry.cs_key.value).second) {
                    unique_stage_hashes.push_back(entry.cs_key.value);
                }
                PreloadComputeItem item{};
                item.key = entry.cs_key;
                item.sdata = std::move(entry.cs_sdata);
                item.stage_spec_digest = entry.cs_stage_digest;
                raw_compute_items.push_back(std::move(item));
            }
        } else {
            if (entry.gfx_key.motion_vectors != 0u &&
                (entry.gfx_key.color_buffers[Shader::MotionVectors::Output].data_format !=
                     Gcn::DataFormat::Format32_32 ||
                 entry.gfx_key.color_buffers[Shader::MotionVectors::Output].num_format !=
                     Gcn::NumberFormat::Uint)) {
                continue;
            }
            if (seen_graphics.insert(entry.gfx_key).second) {
                for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
                    const u64 hash = entry.gfx_key.stage_hashes[stage];
                    if (hash != 0 && needed_stage_set.insert(hash).second) {
                        unique_stage_hashes.push_back(hash);
                    }
                }
                PreloadGraphicsItem item{};
                item.key = entry.gfx_key;
                item.sdata = std::move(entry.gfx_sdata);
                item.stage_spec_digests = entry.gfx_stage_digests;
                raw_graphics_items.push_back(std::move(item));
            }
        }
    }
    parsed_keys.clear();
    parsed_keys.shrink_to_fit();
    const double key_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_key0)
            .count();

    // Phase 1B: Parallel `.meta` + `.spv` load, SPIR-V upgrade, and vkCreateShaderModule for
    // every unique referenced stage across `io_workers` threads.
    const auto t_stg0 = std::chrono::steady_clock::now();
    const u32 stg_count = static_cast<u32>(unique_stage_hashes.size());
    const u32 initial_pso_count =
        static_cast<u32>(raw_compute_items.size() + raw_graphics_items.size());
    const u32 est_standalone_count =
        meta_files.size() > unique_stage_hashes.size()
            ? static_cast<u32>(meta_files.size() - unique_stage_hashes.size())
            : 0u;
    const u32 prewarm_initial_total = stg_count + initial_pso_count + est_standalone_count;
    BbStats::shader_prewarm_done.store(0u, std::memory_order_relaxed);
    BbStats::shader_prewarm_total.store(prewarm_initial_total, std::memory_order_relaxed);
    if (prewarm_initial_total > 0u) {
        BbStats::shader_prewarm_active.store(true, std::memory_order_release);
    }
    prewarm_phase.store(3u, std::memory_order_release);
    prewarm_done_items.store(0u, std::memory_order_relaxed);
    prewarm_total_items.store(stg_count, std::memory_order_relaxed);

    struct LoadedStageEntry {
        u64 perm_hash = 0;
        u64 spec_digest = 0;
        u64 disk_pgm_hash = 0;
        std::unique_ptr<Program> program;
        Shader::StageSpecialization spec{};
        size_t perm_idx = 0;
        Shader::RuntimeInfo runtime_info{};
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
        vk::ShaderModule module{};
        Program::SpirvIoInfo spv_io{};
        bool has_disk_meta = false;
        bool ok = false;
    };
    std::vector<LoadedStageEntry> loaded_stages(unique_stage_hashes.size());
    const bool custom_native_range = Shader::Backend::SPIRV::NativeShadersCustomRange();
    const bool spirv_opt_on = Shader::Backend::SPIRV::SpirvOptEnabled();
    {
        std::atomic<size_t> next_stg{0};
        const auto stage_worker = [&] {
            for (;;) {
                const size_t idx = next_stg.fetch_add(1, std::memory_order_relaxed);
                if (idx >= unique_stage_hashes.size()) {
                    return;
                }
                struct StageTickGuard {
                    std::atomic<u32>& local;
                    ~StageTickGuard() {
                        local.fetch_add(1, std::memory_order_relaxed);
                        BbStats::shader_prewarm_done.fetch_add(1, std::memory_order_relaxed);
                    }
                } tick_guard{prewarm_done_items};
                const u64 perm_hash = unique_stage_hashes[idx];
                auto& item = loaded_stages[idx];
                item.perm_hash = perm_hash;
                try {
                    std::vector<u8> meta;
                    Store().Load(BbCache::BlobType::ShaderMeta, MetaName(perm_hash), meta);
                    if (meta.empty()) {
                        continue;
                    }
                    Serialization::Archive ar{std::move(meta)};
                    item.program = std::make_unique<Program>();
                    item.spec.info = &item.program->info;
                    if (!LoadShaderMeta(ar, item.program->info, item.spec, item.perm_idx,
                                        item.spec_digest, profile)) {
                        continue;
                    }
                    item.disk_pgm_hash = item.program->info.pgm_hash;
                    item.has_disk_meta = true;
                    if (profile.paged_buffers &&
                        item.program->info.pgm_hash == profile.buffer_copy_shader_hash &&
                        (!item.program->info.uses_paged_buffers || item.perm_idx != 0 ||
                         item.spec.buffers.size() < 3 || !item.spec.buffers[1].paged ||
                         !item.spec.buffers[2].paged)) {
                        continue;
                    }
                    item.runtime_info = item.spec.runtime_info;
                    if (item.spec.fetch_shader_data) {
                        item.fetch_shader = item.spec.fetch_shader_data;
                    }

                    const u64 pgm_hash = item.program->info.pgm_hash;
                    const bool bypass_opt_cache =
                        custom_native_range && Shader::Backend::SPIRV::HasNativeShader(pgm_hash);
                    std::vector<u32> spv;
                    bool upgraded_from_raw = false;
                    if (spirv_opt_on) {
                        if (!bypass_opt_cache) {
                            Store().Load(BbCache::BlobType::ShaderBinary,
                                         OptBinaryName(pgm_hash, item.perm_idx, item.spec_digest),
                                         spv);
                            if (!spv.empty() && (spv.size() < 5 || spv[0] != 0x07230203u)) {
                                spv.clear();
                            }
                        }
                        if (spv.empty()) {
                            Store().Load(BbCache::BlobType::ShaderBinary,
                                         BinaryName(pgm_hash, item.perm_idx, item.spec_digest),
                                         spv);
                            if (spv.size() < 5 || spv[0] != 0x07230203u) {
                                if (!spv.empty()) {
                                    throw Serialization::CorruptData{
                                        "damaged SPIR-V in the shader cache"};
                                }
                                continue;
                            }
                            OptimizeSpirvInWarmUp(spv, pgm_hash);
                            upgraded_from_raw = !bypass_opt_cache;
                        }
                    } else {
                        Store().Load(BbCache::BlobType::ShaderBinary,
                                     BinaryName(pgm_hash, item.perm_idx, item.spec_digest), spv);
                        if (spv.size() < 5 || spv[0] != 0x07230203u) {
                            if (!spv.empty()) {
                                throw Serialization::CorruptData{
                                    "damaged SPIR-V in the shader cache"};
                            }
                            continue;
                        }
                    }
                    if (Shader::Backend::SPIRV::EnsureClipDistanceInitializedInSpv(spv)) {
                        upgraded_from_raw = !bypass_opt_cache;
                    }
                    if (item.program->info.hw_stage == Shader::HwStage::Vertex &&
                        IsMotionVsSet1UboSpv(spv) != item.spec.runtime_info.hw.vs.motion_vectors) {
                        continue;
                    }
                    if (item.program->info.hw_stage == Shader::HwStage::Fragment &&
                        item.spec.runtime_info.hw.fs.motion_vectors && !IsMotionFsRg32uiSpv(spv)) {
                        continue;
                    }
                    auto [result, created] = instance.GetDevice().createShaderModule(
                        {.codeSize = spv.size() * sizeof(u32), .pCode = spv.data()});
                    if (result != vk::Result::eSuccess) {
                        throw Serialization::CorruptData{"cached SPIR-V rejected by the driver"};
                    }
                    Shader::Backend::SPIRV::NoteNativeShaderModule(
                        static_cast<u64>(
                            reinterpret_cast<uintptr_t>(static_cast<VkShaderModule>(created))),
                        Shader::Backend::SPIRV::IsNativeShaderSpirv(spv));
                    NoteShaderModuleSpv(created, spv);
                    PipelineStore::ScanSpirvInterfaceLocations(
                        spv, item.spv_io.in_loc_mask, item.spv_io.out_loc_mask,
                        &item.spv_io.has_cldist, &item.spv_io.uses_motion_set1);
                    item.spv_io.valid = true;
                    if (upgraded_from_raw) {
                        PipelineStore::SaveOptShaderBinary(std::move(spv), pgm_hash, item.perm_idx,
                                                           item.spec_digest);
                        driver_cache_dirty.store(true, std::memory_order_relaxed);
                    }
                    item.module = created;
                    item.ok = true;
                } catch (const std::exception& e) {
                    if (num_damaged_atomic.fetch_add(1, std::memory_order_relaxed) == 0) {
                        LOG_WARNING(Render, "Pipeline cache: damaged entry ({})", e.what());
                    }
                }
            }
        };
        const u32 stg_threads = unique_stage_hashes.size() < 8
                                    ? 1u
                                    : std::min<u32>(io_workers, u32(unique_stage_hashes.size()));
        if (stg_threads <= 1) {
            stage_worker();
        } else {
            std::vector<std::thread> sw;
            sw.reserve(stg_threads);
            for (u32 t = 0; t < stg_threads; ++t) {
                sw.emplace_back(stage_worker);
            }
            for (auto& w : sw) {
                w.join();
            }
        }
    }
    if (const u32 damaged = num_damaged_atomic.load(std::memory_order_relaxed); damaged != 0) {
        for (auto& entry : loaded_stages) {
            if (entry.module) {
                instance.GetDevice().destroyShaderModule(entry.module);
                entry.module = nullptr;
            }
        }
        LOG_WARNING(Render, "Pipeline cache: {} damaged entries, rebuilding it", damaged);
        DropPreloaded();
        rebuild();
        return;
    }

    // Merge unique stages into `program_cache` in deterministic `(pgm_hash, perm_idx)` order so
    // `perm 0` always takes precedence over higher perms regardless of OS directory order and
    // `Program::info` pointers are final & immutable before Phase 2 parallel PSO creation.
    std::unordered_map<u64, size_t> disk_perm_hi;
    disk_perm_hi.reserve(loaded_stages.size() + 64);
    std::vector<size_t> valid_stage_indices;
    valid_stage_indices.reserve(loaded_stages.size());
    for (size_t i = 0; i < loaded_stages.size(); ++i) {
        if (loaded_stages[i].has_disk_meta) {
            auto& hi = disk_perm_hi[loaded_stages[i].disk_pgm_hash];
            hi = std::max(hi, loaded_stages[i].perm_idx + 1);
        }
        if (loaded_stages[i].ok && loaded_stages[i].program && loaded_stages[i].module) {
            valid_stage_indices.push_back(i);
        }
    }
    std::sort(valid_stage_indices.begin(), valid_stage_indices.end(),
              [&](size_t a, size_t b) {
                  const auto& ea = loaded_stages[a];
                  const auto& eb = loaded_stages[b];
                  if (ea.program->info.pgm_hash != eb.program->info.pgm_hash) {
                      return ea.program->info.pgm_hash < eb.program->info.pgm_hash;
                  }
                  return ea.perm_idx < eb.perm_idx;
              });

    struct ResolvedStage {
        const Shader::Info* info = nullptr;
        vk::ShaderModule module{};
        u64 spec_digest = 0;
        u16 pure_cube_sampler_mask = 0u;
        Shader::RuntimeInfo runtime_info{};
        Shader::Backend::Bindings start{};
        Program::SpirvIoInfo spv_io{};
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    };
    std::unordered_map<u64, ResolvedStage> resolved_stages;
    resolved_stages.reserve(valid_stage_indices.size() * 2 + 64);
    u32 perm_conflicts = 0u;

    for (const size_t idx : valid_stage_indices) {
        auto& entry = loaded_stages[idx];
        const u64 pgm_hash = entry.program->info.pgm_hash;
        const u16 perm_cube_mask = entry.program->info.PureCubeSamplerMask();
        const Shader::Backend::Bindings stage_start = entry.spec.start;
        vk::ShaderModule chosen_mod = entry.module;
        u16 chosen_cube_mask = perm_cube_mask;
        auto [it_pgm, new_program] = program_cache.try_emplace(pgm_hash);
        if (new_program) {
            it_pgm.value() = std::move(entry.program);
            entry.spec.info = &it_pgm.value()->info;
            it_pgm.value()->info_template = std::make_unique<Shader::Info>(it_pgm.value()->info);
            DirectShaders::NoteProgramCreated(it_pgm.value()->info.pgm_hash, it_pgm.value().get());
            it_pgm.value()->InsertPermut(chosen_mod, std::move(entry.spec), entry.perm_idx,
                                         entry.spv_io, entry.spec_digest, perm_cube_mask);
        } else {
            auto& existing = *it_pgm.value();
            if (entry.program->info.uses_paged_buffers && !existing.info.uses_paged_buffers) {
                existing.info.uses_paged_buffers = true;
                existing.info.buffers = entry.program->info.buffers;
                existing.info_template = std::make_unique<Shader::Info>(existing.info);
            }
            entry.spec.info = &existing.info;
            auto& modules = existing.modules;
            if (entry.perm_idx < modules.size() && modules[entry.perm_idx].module) {
                instance.GetDevice().destroyShaderModule(entry.module);
                if (modules[entry.perm_idx].spec_digest != entry.spec_digest) {
                    ++perm_conflicts;
                    continue;
                }
                chosen_mod = modules[entry.perm_idx].module;
                chosen_cube_mask = modules[entry.perm_idx].pure_cube_sampler_mask;
            } else {
                const auto dup =
                    std::ranges::find(modules, entry.spec_digest, &Program::Module::spec_digest);
                if (dup != modules.end()) {
                    const size_t existing_idx = std::distance(modules.begin(), dup);
                    instance.GetDevice().destroyShaderModule(entry.module);
                    if (entry.perm_idx != existing_idx) {
                        ++perm_conflicts;
                        LOG_WARNING(Render_Vulkan,
                                    "Cached permutation {} of {}_{:x} conflicts with index {}, "
                                    "skipping preload",
                                    entry.perm_idx, entry.program->info.hw_stage,
                                    entry.program->info.pgm_hash, existing_idx);
                        continue;
                    }
                    chosen_mod = dup->module;
                    chosen_cube_mask = dup->pure_cube_sampler_mask;
                } else {
                    existing.InsertPermut(chosen_mod, std::move(entry.spec), entry.perm_idx,
                                          entry.spv_io, entry.spec_digest, perm_cube_mask);
                }
            }
        }
        resolved_stages.emplace(entry.perm_hash,
                                ResolvedStage{
                                    .info = &it_pgm.value()->info,
                                    .module = chosen_mod,
                                    .spec_digest = entry.spec_digest,
                                    .pure_cube_sampler_mask = chosen_cube_mask,
                                    .runtime_info = entry.runtime_info,
                                    .start = stage_start,
                                    .spv_io = entry.spv_io,
                                    .fetch_shader = std::move(entry.fetch_shader),
                                });
    }
    loaded_stages.clear();
    loaded_stages.shrink_to_fit();

    std::vector<PreloadComputeItem> compute_items;
    compute_items.reserve(raw_compute_items.size());
    for (auto& item : raw_compute_items) {
        const auto it = resolved_stages.find(item.key.value);
        if (it == resolved_stages.end() || item.stage_spec_digest == 0ULL ||
            it->second.spec_digest != item.stage_spec_digest) {
            continue;
        }
        item.info = it->second.info;
        item.module = it->second.module;
        item.pure_cube_sampler_mask = it->second.pure_cube_sampler_mask;
        compute_items.push_back(std::move(item));
    }
    std::vector<PreloadGraphicsItem> graphics_items;
    graphics_items.reserve(raw_graphics_items.size());
    for (auto& item : raw_graphics_items) {
        bool all_stages_ok = true;
        Shader::Backend::Bindings check_bnd{};
        u64 fs_in_locs = 0;
        u64 vs_out_locs = 0;
        bool has_fs = false;
        bool has_vs = false;
        bool has_mid_stage = false;
        for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
            const u64 hash = item.key.stage_hashes[stage];
            if (!hash) {
                continue;
            }
            const auto it = resolved_stages.find(hash);
            if (it == resolved_stages.end()) {
                all_stages_ok = false;
                break;
            }
            if (item.stage_spec_digests[stage] == 0ULL ||
                it->second.spec_digest != item.stage_spec_digests[stage]) {
                all_stages_ok = false;
                break;
            }
            // Validate cumulative descriptor binding offsets match the stage's compiled
            // SPIR-V start bindings so stale/recompiled shader cache entries never emit
            // VkPipelineLayout mismatches (VUID-VkGraphicsPipelineCreateInfo-layout-07988/07990).
            if (!(it->second.start == check_bnd)) {
                all_stages_ok = false;
                break;
            }
            it->second.info->AddBindings(check_bnd);
            // Cross-session `perm_idx` reuse can map a non-motion `g_*.key` (`setLayoutCount=1`)
            // onto a Set-1 `motion_addr` VS (or vice versa), triggering VUID-07988 on WarmUp.
            const bool key_mv = (item.key.motion_vectors != 0u);
            if (stage == static_cast<u32>(Shader::SwStage::Fragment)) {
                if (it->second.runtime_info.hw.fs.motion_vectors != key_mv) {
                    all_stages_ok = false;
                    break;
                }
                has_fs = true;
                fs_in_locs = it->second.spv_io.in_loc_mask;
            } else if (stage == static_cast<u32>(Shader::SwStage::Vertex)) {
                if (it->second.runtime_info.hw.vs.motion_vectors != key_mv ||
                    it->second.spv_io.uses_motion_set1 != key_mv) {
                    all_stages_ok = false;
                    break;
                }
                has_vs = true;
                vs_out_locs = it->second.spv_io.out_loc_mask;
            } else if (stage == static_cast<u32>(Shader::SwStage::Geometry) ||
                       stage == static_cast<u32>(Shader::SwStage::TessellationEval)) {
                has_mid_stage = true;
            }
            item.infos[stage] = it->second.info;
            item.modules[stage] = it->second.module;
            item.stage_pure_cube_masks[stage] = it->second.pure_cube_sampler_mask;
            item.runtime_infos[stage] = it->second.runtime_info;
            if (it->second.fetch_shader) {
                item.fetch_shader = it->second.fetch_shader;
            }
        }
        if (all_stages_ok && has_fs && has_vs && !has_mid_stage &&
            item.key.prim_type != Gcn::PrimitiveType::RectList &&
            item.key.prim_type != Gcn::PrimitiveType::QuadList &&
            (fs_in_locs & ~vs_out_locs) != 0ULL) {
            // Skip stale/speculative VS+FS cache pairs whose SPIR-V Location interface is
            // incomplete (VUID-RuntimeSpirv-OpEntryPoint-08743).
            all_stages_ok = false;
        }
        if (all_stages_ok) {
            graphics_items.push_back(std::move(item));
        }
    }
    const double stg_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_stg0)
            .count();

    // Phase 2: Parallel Vulkan graphics & compute PSO compilation against thread-safe
    // VkPipelineCache across worker threads.
    const auto t_pso0 = std::chrono::steady_clock::now();
    const size_t num_compute = compute_items.size();
    const size_t num_graphics = graphics_items.size();
    const size_t total_items = num_compute + num_graphics;
    BbStats::shader_prewarm_done.store(stg_count, std::memory_order_relaxed);
    BbStats::shader_prewarm_total.store(
        stg_count + static_cast<u32>(total_items) + est_standalone_count,
        std::memory_order_relaxed);
    prewarm_phase.store(4u, std::memory_order_release);
    prewarm_done_items.store(0u, std::memory_order_relaxed);
    prewarm_total_items.store(static_cast<u32>(total_items), std::memory_order_relaxed);

    u32 max_pso_workers = io_workers;
    if (!had_driver_cache) {
        max_pso_workers = std::min(max_pso_workers, 8u);
#ifdef _WIN32
        if (instance.GetVendorID() == 0x10deu) {
            const auto gpu_props = instance.GetPhysicalDevice().getProperties();
            const std::string_view dev_name{gpu_props.deviceName.data()};
            const bool is_blackwell =
                (gpu_props.deviceID >= 0x2b00u && gpu_props.deviceID <= 0x2fffu) ||
                dev_name.find("RTX 50") != std::string_view::npos;
            max_pso_workers = is_blackwell ? 1u : std::min(max_pso_workers, 4u);
        }
#endif
    }
    if (const char* env = std::getenv("BB_BAKE_PSO_THREADS"); env && env[0]) {
        const int parsed = std::atoi(env);
        if (parsed >= 1) {
            max_pso_workers = std::clamp(static_cast<u32>(parsed), 1u, io_workers);
        }
    }
    const u32 num_workers =
        total_items < 8
            ? 1u
            : std::min<u32>(max_pso_workers, static_cast<u32>(total_items));

    // When rebuilding a cold driver VkPipelineCache (!had_driver_cache), isolate each worker
    // with its own local VkPipelineCache and merge once after joining to prevent driver-side
    // shared-cache races (e.g. NVIDIA Windows nvgpucomp64.dll 621.xx).
    const bool use_local_caches = !had_driver_cache && num_workers > 1u;
    std::vector<vk::UniquePipelineCache> local_caches;
    if (use_local_caches) {
        local_caches.reserve(num_workers);
        for (u32 t = 0; t < num_workers; ++t) {
            auto [res, cache] = instance.GetDevice().createPipelineCacheUnique({});
            if (res == vk::Result::eSuccess) {
                local_caches.push_back(std::move(cache));
            } else {
                local_caches.emplace_back();
            }
        }
    }

    std::atomic<size_t> next_idx{0};
    std::atomic<u32> parallel_damaged{0};
    const auto worker_fn = [&](u32 tid) {
        const vk::PipelineCache worker_cache =
            (use_local_caches && tid < local_caches.size() && local_caches[tid])
                ? *local_caches[tid]
                : *pipeline_cache;
        for (;;) {
            if (parallel_damaged.load(std::memory_order_relaxed) != 0) {
                return;
            }
            const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= total_items) {
                return;
            }
            try {
                if (idx < num_compute) {
                    auto& item = compute_items[idx];
                    item.built = std::make_unique<ComputePipeline>(
                        instance, scheduler, desc_heap, profile, worker_cache, item.key,
                        *item.info, item.module, item.sdata, true);
                    item.built->SetComputePureCubeSamplerMask(item.pure_cube_sampler_mask);
                } else {
                    auto& item = graphics_items[idx - num_compute];
                    item.built = std::make_unique<GraphicsPipeline>(
                        instance, scheduler, desc_heap, profile, item.key, worker_cache,
                        item.infos, item.runtime_infos, item.fetch_shader, item.modules,
                        item.sdata, true);
                    item.built->SetStagePureCubeSamplerMasks(item.stage_pure_cube_masks);
                }
            } catch (const std::exception& e) {
                if (parallel_damaged.fetch_add(1, std::memory_order_relaxed) == 0) {
                    LOG_WARNING(Render, "Pipeline cache: damaged PSO during parallel warmup ({})",
                                e.what());
                }
                return;
            }
            prewarm_done_items.fetch_add(1, std::memory_order_relaxed);
            const u32 pw_done =
                BbStats::shader_prewarm_done.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (boot_bake_pending.load(std::memory_order_relaxed)) {
                const u32 pw_tot = BbStats::shader_prewarm_total.load(std::memory_order_relaxed);
                BbStats::boot_bake_done.store(pw_done, std::memory_order_relaxed);
                BbStats::boot_bake_total.store(pw_tot, std::memory_order_relaxed);
                if (pw_tot > 0u) {
                    const u32 cur_pct = BbStats::boot_bake_pct.load(std::memory_order_relaxed);
                    u32 pct = cur_pct;
                    if (cur_pct >= 85u) {
                        // Post-child-bake WarmUp reload: smoothly sweep 94% -> 99%.
                        pct = 94u + static_cast<u32>((u64(pw_done) * 5u) / pw_tot);
                        pct = std::min(pct, 99u);
                    } else {
                        const u32 cap = had_driver_cache ? 12u : 82u;
                        pct = std::min(cap, static_cast<u32>((u64(pw_done) * cap) / pw_tot));
                    }
                    u32 prev = cur_pct;
                    while (pct > prev && !BbStats::boot_bake_pct.compare_exchange_weak(
                                             prev, pct, std::memory_order_relaxed)) {
                    }
                }
            }
        }
    };

    if (num_workers <= 1) {
        worker_fn(0u);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(num_workers);
        for (u32 t = 0; t < num_workers; ++t) {
            workers.emplace_back(worker_fn, t);
        }
        for (auto& w : workers) {
            w.join();
        }
    }
    if (use_local_caches && pipeline_cache) {
        std::vector<vk::PipelineCache> raw;
        raw.reserve(local_caches.size());
        for (const auto& c : local_caches) {
            if (c) {
                raw.push_back(*c);
            }
        }
        if (!raw.empty()) {
            (void)instance.GetDevice().mergePipelineCaches(*pipeline_cache, raw);
        }
        local_caches.clear();
    }

    if (parallel_damaged.load(std::memory_order_relaxed) != 0) {
        LOG_WARNING(Render, "Pipeline cache: {} damaged PSOs, rebuilding cache",
                    parallel_damaged.load());
        compute_items.clear();
        graphics_items.clear();
        DropPreloaded();
        rebuild();
        return;
    }

    // Phase 3: Commit prewarmed PSOs into PipelineCache maps.
    compute_pipelines.reserve(num_compute);
    for (auto& item : compute_items) {
        if (item.built) {
            compute_pipelines.emplace(item.key, std::move(item.built));
        }
    }
    {
        std::unique_lock gr_lk{graphics_pipelines_mutex};
        graphics_pipelines.reserve(num_graphics);
        for (auto& item : graphics_items) {
            if (item.built) {
                graphics_pipelines.emplace(item.key, std::move(item.built));
            }
        }
    }
    const double pso_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_pso0)
            .count();

    // Phase 3B: Parallel preload of all standalone pre-baked ShaderMeta entries (from --bake-shaders)
    // using the `.meta` list already gathered in Phase 1. Already-resident stage hashes are filtered
    // by filename BEFORE opening any file, and remaining `.meta` + `.spv` reads run across `io_workers`.
    const auto t_meta0 = std::chrono::steady_clock::now();
    prewarm_phase.store(5u, std::memory_order_release);
    struct StandalonePreload {
        std::filesystem::path meta_path;
        std::unique_ptr<Program> program;
        Shader::StageSpecialization spec{};
        size_t perm_idx = 0;
        u64 spec_digest = 0;
        u64 disk_pgm_hash = 0;
        vk::ShaderModule module{};
        Program::SpirvIoInfo spv_io{};
        bool has_disk_meta = false;
        bool ok = false;
    };
    std::unordered_set<u64> resident_perm_hashes;
    resident_perm_hashes.reserve(program_cache.size() * 2 + 64);
    for (const auto& [ph, prog] : program_cache) {
        if (!prog) {
            continue;
        }
        for (size_t pi = 0; pi < prog->modules.size(); ++pi) {
            if (prog->modules[pi].module) {
                resident_perm_hashes.insert(HashCombine(ph, pi));
            }
        }
    }
    std::vector<StandalonePreload> standalone_metas;
    standalone_metas.reserve(meta_files.size());
    for (auto& mp : meta_files) {
        u64 stem_hash = 0;
        if (ParseHexFilenameStem(mp, stem_hash) && resident_perm_hashes.contains(stem_hash)) {
            continue;
        }
        standalone_metas.push_back(StandalonePreload{.meta_path = std::move(mp)});
    }
    prewarm_done_items.store(0u, std::memory_order_relaxed);
    prewarm_total_items.store(static_cast<u32>(standalone_metas.size()),
                              std::memory_order_relaxed);
    if (!standalone_metas.empty()) {
        const u32 prewarm_base = stg_count + static_cast<u32>(total_items);
        BbStats::shader_prewarm_done.store(prewarm_base, std::memory_order_relaxed);
        BbStats::shader_prewarm_total.store(
            prewarm_base + static_cast<u32>(standalone_metas.size()),
            std::memory_order_relaxed);
        BbStats::shader_prewarm_active.store(true, std::memory_order_release);

        std::atomic<size_t> next_meta{0};
        auto meta_worker = [&] {
            for (;;) {
                const size_t idx = next_meta.fetch_add(1, std::memory_order_relaxed);
                if (idx >= standalone_metas.size()) {
                    return;
                }
                struct MetaTickGuard {
                    std::atomic<u32>& local;
                    ~MetaTickGuard() {
                        local.fetch_add(1, std::memory_order_relaxed);
                        BbStats::shader_prewarm_done.fetch_add(1, std::memory_order_relaxed);
                    }
                } tick_guard{prewarm_done_items};
                auto& item = standalone_metas[idx];
                try {
                    std::vector<u8> raw_meta;
                    if (!BbCache::BlobStore::LoadFile(item.meta_path, raw_meta)) {
                        continue;
                    }
                    if (raw_meta.size() >= 24) {
                        u64 ph_comb = 0;
                        std::memcpy(&ph_comb, raw_meta.data() + 8, sizeof(u64));
                        if (resident_perm_hashes.contains(ph_comb)) {
                            continue;
                        }
                    }
                    Serialization::Archive ar{std::move(raw_meta)};
                    item.program = std::make_unique<Program>();
                    item.spec.info = &item.program->info;
                    if (!LoadShaderMeta(ar, item.program->info, item.spec, item.perm_idx,
                                        item.spec_digest, profile)) {
                        continue;
                    }
                    item.disk_pgm_hash = item.program->info.pgm_hash;
                    item.has_disk_meta = true;
                    const u64 pgm_hash = item.program->info.pgm_hash;
                    const bool bypass_opt_cache =
                        custom_native_range && Shader::Backend::SPIRV::HasNativeShader(pgm_hash);
                    std::vector<u32> spv;
                    bool upgraded = false;
                    if (spirv_opt_on) {
                        if (!bypass_opt_cache) {
                            Store().Load(BbCache::BlobType::ShaderBinary,
                                         OptBinaryName(pgm_hash, item.perm_idx, item.spec_digest),
                                         spv);
                            if (!spv.empty() && (spv.size() < 5 || spv[0] != 0x07230203u)) {
                                spv.clear();
                            }
                        }
                        if (spv.empty()) {
                            if (!bypass_opt_cache) {
                                // Standalone `.meta` entries have no prewarmed PSO key; skip
                                // synchronous CPU spirv-opt here so toggling opt flags (e.g.
                                // BB_SHADER_FAST_FP=0) never stalls startup for 20+ seconds across
                                // 5,000+ unused shaders. They compile/optimize lazily on demand.
                                continue;
                            }
                            Store().Load(BbCache::BlobType::ShaderBinary,
                                         BinaryName(pgm_hash, item.perm_idx, item.spec_digest),
                                         spv);
                            if (spv.size() < 5 || spv[0] != 0x07230203u) {
                                continue;
                            }
                            OptimizeSpirvInWarmUp(spv, pgm_hash);
                        }
                    } else {
                        Store().Load(BbCache::BlobType::ShaderBinary,
                                     BinaryName(pgm_hash, item.perm_idx, item.spec_digest), spv);
                        if (spv.size() < 5 || spv[0] != 0x07230203u) {
                            continue;
                        }
                    }
                    if (Shader::Backend::SPIRV::EnsureClipDistanceInitializedInSpv(spv)) {
                        upgraded = !bypass_opt_cache;
                    }
                    if (item.program->info.hw_stage == Shader::HwStage::Vertex &&
                        IsMotionVsSet1UboSpv(spv) != item.spec.runtime_info.hw.vs.motion_vectors) {
                        continue;
                    }
                    if (item.program->info.hw_stage == Shader::HwStage::Fragment &&
                        item.spec.runtime_info.hw.fs.motion_vectors && !IsMotionFsRg32uiSpv(spv)) {
                        continue;
                    }
                    auto [res, created] = instance.GetDevice().createShaderModule(
                        {.codeSize = spv.size() * sizeof(u32), .pCode = spv.data()});
                    if (res != vk::Result::eSuccess) {
                        continue;
                    }
                    Shader::Backend::SPIRV::NoteNativeShaderModule(
                        static_cast<u64>(
                            reinterpret_cast<uintptr_t>(static_cast<VkShaderModule>(created))),
                        Shader::Backend::SPIRV::IsNativeShaderSpirv(spv));
                    NoteShaderModuleSpv(created, spv);
                    PipelineStore::ScanSpirvInterfaceLocations(
                        spv, item.spv_io.in_loc_mask, item.spv_io.out_loc_mask,
                        &item.spv_io.has_cldist, &item.spv_io.uses_motion_set1);
                    item.spv_io.valid = true;
                    if (upgraded) {
                        PipelineStore::SaveOptShaderBinary(std::move(spv), pgm_hash, item.perm_idx,
                                                           item.spec_digest);
                        driver_cache_dirty.store(true, std::memory_order_relaxed);
                    }
                    item.module = created;
                    item.ok = true;
                } catch (const std::exception&) {
                }
            }
        };
        const u32 meta_threads = standalone_metas.size() < 8
                                     ? 1u
                                     : std::min<u32>(io_workers, u32(standalone_metas.size()));
        if (meta_threads <= 1) {
            meta_worker();
        } else {
            std::vector<std::thread> mworkers;
            mworkers.reserve(meta_threads);
            for (u32 t = 0; t < meta_threads; ++t) {
                mworkers.emplace_back(meta_worker);
            }
            for (auto& w : mworkers) {
                w.join();
            }
        }
        std::vector<size_t> valid_standalone;
        valid_standalone.reserve(standalone_metas.size());
        for (size_t i = 0; i < standalone_metas.size(); ++i) {
            if (standalone_metas[i].has_disk_meta) {
                auto& hi = disk_perm_hi[standalone_metas[i].disk_pgm_hash];
                hi = std::max(hi, standalone_metas[i].perm_idx + 1);
            }
            if (standalone_metas[i].ok && standalone_metas[i].program &&
                standalone_metas[i].module) {
                valid_standalone.push_back(i);
            }
        }
        std::sort(valid_standalone.begin(), valid_standalone.end(), [&](size_t a, size_t b) {
            const auto& sa = standalone_metas[a];
            const auto& sb = standalone_metas[b];
            if (sa.program->info.pgm_hash != sb.program->info.pgm_hash) {
                return sa.program->info.pgm_hash < sb.program->info.pgm_hash;
            }
            return sa.perm_idx < sb.perm_idx;
        });
        program_cache.reserve(program_cache.size() + valid_standalone.size());
        for (const size_t sidx : valid_standalone) {
            auto& item = standalone_metas[sidx];
            const u64 pgm_hash = item.program->info.pgm_hash;
            const u16 perm_cube_mask = item.program->info.PureCubeSamplerMask();
            auto [it_pgm, is_new] = program_cache.try_emplace(pgm_hash);
            if (is_new) {
                it_pgm.value() = std::move(item.program);
                item.spec.info = &it_pgm.value()->info;
                it_pgm.value()->info_template =
                    std::make_unique<Shader::Info>(it_pgm.value()->info);
                DirectShaders::NoteProgramCreated(pgm_hash, it_pgm.value().get());
                it_pgm.value()->InsertPermut(item.module, std::move(item.spec), item.perm_idx,
                                             item.spv_io, item.spec_digest, perm_cube_mask);
            } else {
                auto& existing = *it_pgm.value();
                if (item.program->info.uses_paged_buffers && !existing.info.uses_paged_buffers) {
                    existing.info.uses_paged_buffers = true;
                    existing.info.buffers = item.program->info.buffers;
                    existing.info_template = std::make_unique<Shader::Info>(existing.info);
                }
                item.spec.info = &existing.info;
                if (item.perm_idx < existing.modules.size() &&
                    existing.modules[item.perm_idx].module) {
                    instance.GetDevice().destroyShaderModule(item.module);
                } else {
                    const auto dup = std::ranges::find(existing.modules, item.spec_digest,
                                                       &Program::Module::spec_digest);
                    if (dup != existing.modules.end()) {
                        instance.GetDevice().destroyShaderModule(item.module);
                    } else {
                        existing.InsertPermut(item.module, std::move(item.spec), item.perm_idx,
                                              item.spv_io, item.spec_digest, perm_cube_mask);
                    }
                }
            }
        }
    }
    // Preserve monotonic `min_next_perm_idx` across every on-disk `.meta` slot seen during WarmUp
    // (including standalone entries skipped due to deferred optimization) so runtime compiles and
    // incremental pre-bakes can never reuse/overwrite an existing on-disk `perm_idx`.
    for (const auto& [pgm_hash, hi] : disk_perm_hi) {
        if (hi == 0) {
            continue;
        }
        if (const auto pit = program_cache.find(pgm_hash);
            pit != program_cache.end() && pit->second) {
            pit->second->ReserveDiskPermIdx(hi - 1);
        }
    }
    const double meta_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_meta0)
            .count();

    run_post_warmup();

    const auto opt_stats = Shader::Backend::SPIRV::GetAndResetSpirvOptStats();
    if (opt_stats.modules_optimized > 0 || opt_stats.modules_failed > 0) {
        const double pct =
            opt_stats.words_before > 0
                ? 100.0 * (double(opt_stats.words_before) - double(opt_stats.words_after)) /
                      double(opt_stats.words_before)
                : 0.0;
        std::printf("[bb_vulkan] Step 5.4 SPIR-V Optimizer (HW_INTERP=%d, FAST_FP=%d, NATIVE=%d): "
                    "upgraded %u cached modules (%llu -> %llu words, -%.2f%%, NativeRepl=%u, "
                    "HwInterpMods=%u, Varyings=%llu, Channels=%llu, IntNudges=%llu, "
                    "SafeRsqMul=%llu/%llu, Vec4Out=%llu, SelfMinMax=%llu, NoContract=-%llu, "
                    "LegacyMulFold=%llu, InfNanStrip=%u, failed=%u) in %.1f ms\n",
                    Shader::Backend::SPIRV::HwInterpEnabled() ? 1 : 0,
                    Shader::Backend::SPIRV::FastFpEnabled() ? 1 : 0,
                    Shader::Backend::SPIRV::NativeShadersEnabled() ? 1 : 0,
                    opt_stats.modules_optimized,
                    static_cast<unsigned long long>(opt_stats.words_before),
                    static_cast<unsigned long long>(opt_stats.words_after), pct,
                    opt_stats.native_replaced, opt_stats.hw_interp_modules,
                    static_cast<unsigned long long>(opt_stats.hw_interp_varyings),
                    static_cast<unsigned long long>(opt_stats.hw_interp_channels),
                    static_cast<unsigned long long>(opt_stats.hw_interp_int_nudges),
                    static_cast<unsigned long long>(opt_stats.safe_rsq_muls_folded),
                    static_cast<unsigned long long>(opt_stats.safe_rsq_guards_emitted),
                    static_cast<unsigned long long>(opt_stats.vec4_out_stores_coalesced),
                    static_cast<unsigned long long>(opt_stats.self_minmax_folded),
                    static_cast<unsigned long long>(opt_stats.nocontract_stripped),
                    static_cast<unsigned long long>(opt_stats.legacy_mul_folded),
                    opt_stats.inf_nan_preserve_stripped, opt_stats.modules_failed,
                    double(opt_stats.total_ns) / 1e6);
    }

    const u32 num_pipelines =
        static_cast<u32>(compute_pipelines.size() + graphics_pipelines.size());
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("[bb_vulkan] V4.2 Prewarmed %zu graphics + %zu compute PSOs (%zu programs) across "
                "%u threads in %.1f ms [scan=%.0f key=%.0f stg=%.0f pso=%.0f meta=%.0f] "
                "(VkPipelineCache=%s, %.2f MiB, SPIRV_OPT=%d, FAST_FP=%d, HW_INTERP=%d, NATIVE=%d)\n",
                graphics_pipelines.size(), compute_pipelines.size(), program_cache.size(),
                io_workers, elapsed_ms, scan_ms, key_ms, stg_ms, pso_ms, meta_ms,
                had_driver_cache ? "HIT" : "SEEDED",
                double(loaded_driver_bytes) / (1024.0 * 1024.0),
                Shader::Backend::SPIRV::SpirvOptEnabled() ? 1 : 0,
                Shader::Backend::SPIRV::FastFpEnabled() ? 1 : 0,
                Shader::Backend::SPIRV::HwInterpEnabled() ? 1 : 0,
                Shader::Backend::SPIRV::NativeShadersEnabled() ? 1 : 0);
    std::fflush(stdout);
    LOG_INFO(Render, "Preloaded {} pipelines ({} graphics, {} compute) in {:.1f} ms",
             num_pipelines, graphics_pipelines.size(), compute_pipelines.size(), elapsed_ms);
    const u32 stale_pipelines = (num_total > num_pipelines) ? (num_total - num_pipelines) : 0u;
    if (stale_pipelines > 0u) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    stale_pipelines);
    }
    const bool has_codegen_override = [&]() noexcept {
        if (!Shader::Backend::SPIRV::SpirvOptEnabled() ||
            !Shader::Backend::SPIRV::NativeShadersEnabled() ||
            !Shader::Backend::SPIRV::FastFpEnabled() ||
            !Shader::Backend::SPIRV::HwInterpEnabled()) {
            return true;
        }
        const auto is_zero = [](const char* k) noexcept {
            const char* v = std::getenv(k);
            return v && v[0] == '0';
        };
        return is_zero("BB_GDS_SUBGROUP") || is_zero("BB_EARLY_FRAGMENT_TESTS") ||
               is_zero("BB_VS_INVARIANT") || is_zero("BB_AUTO_BAKE");
    }();
    const bool allow_auto_heal =
        !has_codegen_override &&
        Shader::Backend::SPIRV::NativeShaderBisectEpoch() == 0u &&
        !Shader::Backend::SPIRV::NativeShadersCustomRange();
    if (allow_auto_heal && (perm_conflicts >= 1u || stale_pipelines >= 32u)) {
        std::printf("[bb_vulkan] Detected corrupted shader cache (perm_conflicts=%u, stale=%u); "
                    "auto-clearing cache so next boot/pre-bake rebuilds cleanly\n",
                    perm_conflicts, stale_pipelines);
        std::fflush(stdout);
        if (driver_cache_save_thread.joinable()) {
            driver_cache_save_thread.join();
        }
        DropPreloaded();
        InitDriverPipelineCache(false);
        Store().Clear();
        Store().FinishPreload();
        SaveProfile();
        return;
    }

    // Only spawn the background VkPipelineCache snapshot AFTER the auto-heal check so
    // InitDriverPipelineCache(false) can never destroy pipeline_cache concurrently with
    // vkGetPipelineCacheData(), and never overwrite the default cache during debug bisect runs.
    prewarm_phase.store(6u, std::memory_order_release);
    const bool dirty_after_warmup = driver_cache_dirty.load(std::memory_order_relaxed);
    if (!has_codegen_override && (!had_driver_cache || dirty_after_warmup) &&
        !boot_bake_pending.load(std::memory_order_relaxed) &&
        (total_items > 0 || !program_cache.empty() || dirty_after_warmup)) {
        const char* sync_env = std::getenv("BB_PREWARM_SYNC");
        const char* exp_env = std::getenv("BB_EXPORT_RECIPES");
        if ((sync_env && sync_env[0] == '1') || (exp_env && exp_env[0] == '1')) {
            SaveDriverPipelineCache();
        } else if (AllowBackgroundDriverCacheSave() &&
                   !driver_cache_save_inflight.exchange(true, std::memory_order_acq_rel)) {
            last_driver_cache_save_sec = static_cast<u32>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            if (driver_cache_save_thread.joinable()) {
                driver_cache_save_thread.join();
            }
            driver_cache_save_thread = std::thread([this]() {
                Common::SetCurrentThreadName("bb:DrvCacheSave");
                Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                SaveDriverPipelineCache();
                driver_cache_save_inflight.store(false, std::memory_order_release);
            });
        }
    }

    // Optional developer export mode (`BB_EXPORT_RECIPES=1`): exports all extra runtime shader
    // permutations (`perm >= 1`) plus all Graphics/Compute PSO keys loaded from the local cache
    // into `RecipeCatalog`'s capture file so `tools/merge_recipes.py` can build `data/shader_recipes.bbrc`.
    if (const char* exp = std::getenv("BB_EXPORT_RECIPES"); exp && exp[0] == '1') {
        auto& cat = RecipeCatalog::Get();
        std::unordered_set<u64> pso_stage_hashes;
        pso_stage_hashes.reserve(graphics_items.size() * 2);
        for (const auto& gi : graphics_items) {
            for (u64 sh_h : gi.key.stage_hashes) {
                if (sh_h != 0) pso_stage_hashes.insert(sh_h);
            }
        }
        for (const auto& [h, prog] : program_cache) {
            if (!prog) continue;
            for (size_t i = 0; i < prog->modules.size(); ++i) {
                const auto& m = prog->modules[i];
                if (!m.module) continue;
                const u64 ph = HashCombine(h, i);
                if (i >= 1 || pso_stage_hashes.contains(ph)) {
                    cat.CaptureStageIfUnknown(prog->info, m.spec, ph, i);
                }
            }
        }
        for (const auto& gi : graphics_items) {
            cat.CaptureGraphicsPsoIfUnknown(gi.key, std::hash<GraphicsPipelineKey>{}(gi.key),
                                            gi.sdata);
        }
        for (const auto& ci : compute_items) {
            cat.CaptureComputePsoIfUnknown(ci.key);
        }
        const auto st = cat.GetStats();
        std::printf("[bb_vulkan] RecipeCatalog: BB_EXPORT_RECIPES captured %zu stage perms + "
                    "%zu gfx PSOs + %zu cs PSOs -> %s\n",
                    st.captured_stages, st.captured_gfx_psos, st.captured_cs_psos,
                    cat.CapturePath().string().c_str());
        std::fflush(stdout);
    }
    Store().FinishPreload();
}

void PipelineCache::Sync() {
    prewarm_cancel.store(true, std::memory_order_release);
    {
        std::scoped_lock lk{prewarm_join_mutex};
        if (prewarm_thread.joinable()) {
            prewarm_thread.join();
        }
    }
    StopBackgroundAutoBake();
    WaitCompilerIdle();
    if (driver_cache_save_thread.joinable()) {
        driver_cache_save_thread.join();
    }
    if (driver_cache_dirty.load(std::memory_order_relaxed)) {
        SaveDriverPipelineCache();
    }
    RecipeCatalog::Get().Shutdown();
    Store().Close();
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Central catalog of named Bloodborne PS4 shader identities (Step 8a).
// Entries with `in_manifest == true` are cross-checked against dantelion_gx/shaders/shaders_manifest.json
// by `shader-ids-test` in CI so typos or stale hashes fail immediately.
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace Shader::Ids {

enum class Stage : std::uint8_t {
    Vertex,
    Fragment,
    Compute,
};

struct ShaderId {
    std::uint64_t hash;
    Stage stage;
    const char* ppo_name;
    const char* role;
    bool in_manifest;
};

// ---- Vertex Shaders (VS) ----
inline constexpr ShaderId kVsDummyIndirect{
    0x89cda9e4ull, Stage::Vertex, "procedural_dummy_indirect_vs",
    "Attachmentless dummy indirect draw VS", false};
inline constexpr ShaderId kVsLightAcc{
    0x8747a367ull, Stage::Vertex, "Filter\\GXLightAcc.vpo",
    "Deferred point/spot light accumulation tile VS", true};
inline constexpr ShaderId kVsGxSimple{
    0x34e8a281ull, Stage::Vertex, "GXSimple_V.vpo",
    "Scaleform / UI primary trigger quad VS", true};
inline constexpr ShaderId kVsUiScaleformA{
    0x81d336ceull, Stage::Vertex, "scaleform_ui_a_vs",
    "Scaleform UI movie VS (variant A)", false};
inline constexpr ShaderId kVsUiScaleformB{
    0x09957251ull, Stage::Vertex, "scaleform_ui_b_vs",
    "Scaleform UI movie VS (variant B)", false};
inline constexpr ShaderId kVsScreenSpaceQuad{
    0x0b0acf50ull, Stage::Vertex, "ScreenSpaceQuadShader.vpo",
    "Fullscreen post-effect / VSM blur quad VS", true};
inline constexpr ShaderId kVsScreenSpaceShadow{
    0x061fbbf6ull, Stage::Vertex, "Filter\\GXScreenSpaceShadow.vpo",
    "Screen-space shadow fullscreen VS", true};
inline constexpr ShaderId kVsLightShaft{
    0x637500e0ull, Stage::Vertex, "GXFfxLightShaft.vpo",
    "Volumetric light-shaft VS", true};
inline constexpr ShaderId kVsLegacyShadow{
    0x167daba6ull, Stage::Vertex, "legacy_shadow_depth_vs",
    "Legacy depth-only shadow caster VS", false};
inline constexpr ShaderId kVsInstancedGbufA{
    0x6a833138ull, Stage::Vertex, "instanced_gbuf_a_vs",
    "Instanced G-Buffer foliage/prop VS (variant A)", false};
inline constexpr ShaderId kVsInstancedGbufB{
    0xecbef4c7ull, Stage::Vertex, "instanced_gbuf_b_vs",
    "Instanced G-Buffer foliage/prop VS (variant B)", false};
inline constexpr ShaderId kVsYebisScaleA{
    0x7d668276ull, Stage::Vertex, "yebis_scale_a_vs",
    "Yebis2 fullscreen scaled quad VS (variant A)", false};
inline constexpr ShaderId kVsYebisScaleB{
    0x1ea5a07eull, Stage::Vertex, "yebis_scale_b_vs",
    "Yebis2 fullscreen scaled quad VS (variant B)", false};
inline constexpr ShaderId kVsYebisScaleC{
    0xd3ca03f3ull, Stage::Vertex, "yebis_scale_c_vs",
    "Yebis2 fullscreen scaled quad VS (variant C)", false};

// ---- Pixel Shaders (PS) ----
inline constexpr ShaderId kPsDisplayGammaLut1d{
    0x38d65b32ull, Stage::Fragment, "display_gamma_lut1d_ps",
    "Final display gamma 1D LUT copy PS (fused into Presenter::EncodePass)", false};
inline constexpr ShaderId kPsSsr{
    0x6c2323c2ull, Stage::Fragment, "Filter\\GXSsr.ppo",
    "Screen-space reflections trace PS", true};
inline constexpr ShaderId kPsLightCmbAlbedo{
    0x8650418full, Stage::Fragment, "Filter\\GXLightCmbAlbedo.ppo",
    "Deferred lighting albedo combine PS", true};
inline constexpr ShaderId kPsCompositeShadowMask{
    0xa291c498ull, Stage::Fragment, "Filter\\GXRend_CompositeShadowMask.ppo",
    "Deferred shadow mask composite PS", true};
inline constexpr ShaderId kPsSampleColor1{
    0x86e96401ull, Stage::Fragment, "SampleColor1.ppo",
    "Post-tonemap fullscreen color copy PS", true};

// Post-Yebis GXGlowFilter / Bloom passes
inline constexpr ShaderId kPsEmissiveToGlow{
    0x57f3b8c2ull, Stage::Fragment, "EmissiveToGlowPS.ppo",
    "GXGlowFilter emissive extraction PS", true};
inline constexpr ShaderId kPsSample13Glow{
    0x8c08444cull, Stage::Fragment, "Sample13WeightforGlow.ppo",
    "GXGlowFilter 13-tap glow blur PS", true};
inline constexpr ShaderId kPsPointSampleColor1{
    0xf7229091ull, Stage::Fragment, "PointSampleColor1.ppo",
    "GXGlowFilter point downsample PS", true};
inline constexpr ShaderId kPsSample13GlowKernel{
    0xa61e325dull, Stage::Fragment, "Sample13WeightforGlowKernel.ppo",
    "GXGlowFilter 13-tap kernel PS", true};

// Post-Yebis color-paraffin filter passes (Pass 0x34/0x0a, sub_e5a010)
inline constexpr ShaderId kPsLineColorParaffinOverlay{
    0x31d97e63ull, Stage::Fragment, "LineColorParaffinOverrayPS.ppo",
    "Post-Yebis linear color paraffin overlay PS", true};
inline constexpr ShaderId kPsLineColorParaffin{
    0x5d38bb03ull, Stage::Fragment, "LineColorParaffinPS.ppo",
    "Post-Yebis linear color paraffin PS", true};
inline constexpr ShaderId kPsRadiationColorParaffinOverlay{
    0x97e01a6full, Stage::Fragment, "RadiationColorParaffinOverrayPS.ppo",
    "Post-Yebis radial color paraffin overlay PS", true};
inline constexpr ShaderId kPsRadiationColorParaffin{
    0xa1eeb6a2ull, Stage::Fragment, "RadiationColorParaffinPS.ppo",
    "Post-Yebis radial color paraffin PS", true};

// Guest built-in anti-aliasing passes
inline constexpr ShaderId kPsDlaa{
    0xda1faca9ull, Stage::Fragment, "DLAA.ppo",
    "Guest Yebis2 DLAA PS", true};
inline constexpr ShaderId kPsFxaa{
    0x894de4ceull, Stage::Fragment, "FXAA.ppo",
    "Guest Yebis2 FXAA PS", true};
inline constexpr ShaderId kPsFxaa3{
    0x309a6f67ull, Stage::Fragment, "FXAA3.ppo",
    "Guest Yebis2 FXAA3 PS", true};
inline constexpr ShaderId kPsFxaa3Hq{
    0x6c5edb96ull, Stage::Fragment, "FXAA3HQ.ppo",
    "Guest Yebis2 FXAA3HQ PS", true};

// Alpha-tested G-Buffer foliage / hair / grating material PS shaders
inline constexpr ShaderId kPsAlphaTestGbuf0{
    0x1c3953c6ull, Stage::Fragment, "gbuf_alphatest_0_ps",
    "Alpha-tested G-Buffer material PS #0", false};
inline constexpr ShaderId kPsAlphaTestGbuf1{
    0x70bb42afull, Stage::Fragment, "gbuf_alphatest_1_ps",
    "Alpha-tested G-Buffer material PS #1", false};
inline constexpr ShaderId kPsAlphaTestGbuf2{
    0xdbeccd9cull, Stage::Fragment, "gbuf_alphatest_2_ps",
    "Alpha-tested G-Buffer material PS #2", false};
inline constexpr ShaderId kPsAlphaTestGbuf3{
    0x2140da2bull, Stage::Fragment, "gbuf_alphatest_3_ps",
    "Alpha-tested G-Buffer material PS #3", false};
inline constexpr ShaderId kPsAlphaTestGbuf4{
    0x998b035eull, Stage::Fragment, "gbuf_alphatest_4_ps",
    "Alpha-tested G-Buffer material PS #4", false};
inline constexpr ShaderId kPsAlphaTestGbuf5{
    0xa89e01e9ull, Stage::Fragment, "gbuf_alphatest_5_ps",
    "Alpha-tested G-Buffer material PS #5", false};
inline constexpr ShaderId kPsAlphaTestGbuf6{
    0x0f54e5f9ull, Stage::Fragment, "gbuf_alphatest_6_ps",
    "Alpha-tested G-Buffer material PS #6", false};

// ---- Compute Shaders (CS) ----
inline constexpr ShaderId kCsFfxSim{
    0x9a9cf8a9ull, Stage::Compute, "ffx_particle_sim_cs",
    "FFX GPU particle simulation compute shader", false};

inline constexpr std::array<ShaderId, 38> kAllKnownShaders{{
    kVsDummyIndirect,     kVsLightAcc,           kVsGxSimple,          kVsUiScaleformA,
    kVsUiScaleformB,      kVsScreenSpaceQuad,    kVsScreenSpaceShadow, kVsLightShaft,
    kVsLegacyShadow,      kVsInstancedGbufA,     kVsInstancedGbufB,    kVsYebisScaleA,
    kVsYebisScaleB,       kVsYebisScaleC,        kPsDisplayGammaLut1d, kPsSsr,
    kPsLightCmbAlbedo,    kPsCompositeShadowMask, kPsSampleColor1,     kPsEmissiveToGlow,
    kPsSample13Glow,      kPsPointSampleColor1,  kPsSample13GlowKernel,
    kPsLineColorParaffinOverlay, kPsLineColorParaffin,
    kPsRadiationColorParaffinOverlay, kPsRadiationColorParaffin, kPsDlaa,
    kPsFxaa,              kPsFxaa3,              kPsFxaa3Hq,           kPsAlphaTestGbuf0,
    kPsAlphaTestGbuf1,    kPsAlphaTestGbuf2,     kPsAlphaTestGbuf3,    kPsAlphaTestGbuf4,
    kPsAlphaTestGbuf5,    kPsAlphaTestGbuf6,
}};

[[nodiscard]] constexpr std::span<const ShaderId> AllKnownShaders() noexcept {
    return kAllKnownShaders;
}

[[nodiscard]] constexpr bool IsInstancedGbufVs(std::uint64_t hash) noexcept {
    return hash == kVsInstancedGbufA.hash || hash == kVsInstancedGbufB.hash;
}

[[nodiscard]] constexpr bool IsAlphaTestGbufPs(std::uint64_t hash) noexcept {
    return hash == kPsAlphaTestGbuf0.hash || hash == kPsAlphaTestGbuf1.hash ||
           hash == kPsAlphaTestGbuf2.hash || hash == kPsAlphaTestGbuf3.hash ||
           hash == kPsAlphaTestGbuf4.hash || hash == kPsAlphaTestGbuf5.hash ||
           hash == kPsAlphaTestGbuf6.hash;
}

[[nodiscard]] constexpr bool IsGlowFilterPs(std::uint64_t hash) noexcept {
    return hash == kPsEmissiveToGlow.hash || hash == kPsSample13Glow.hash ||
           hash == kPsPointSampleColor1.hash || hash == kPsSample13GlowKernel.hash;
}

[[nodiscard]] constexpr bool IsGuestAaPs(std::uint64_t hash) noexcept {
    return hash == kPsDlaa.hash || hash == kPsFxaa.hash || hash == kPsFxaa3.hash ||
           hash == kPsFxaa3Hq.hash;
}

[[nodiscard]] constexpr bool IsPostTonemapCopyPs(std::uint64_t hash) noexcept {
    return hash == kPsSampleColor1.hash || hash == kPsLightCmbAlbedo.hash ||
           hash == kPsCompositeShadowMask.hash;
}

[[nodiscard]] constexpr bool IsPostTonemapFilterPs(std::uint64_t hash) noexcept {
    return hash == kPsLineColorParaffinOverlay.hash || hash == kPsLineColorParaffin.hash ||
           hash == kPsRadiationColorParaffinOverlay.hash ||
           hash == kPsRadiationColorParaffin.hash;
}

} // namespace Shader::Ids

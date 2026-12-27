// SPDX-License-Identifier: GPL-2.0-or-later
// Block 5, Step 5.4: Native Vulkan 1.3 GLSL -> SPIR-V shader replacement registry.
#pragma once

#include <span>
#include <vector>

#include "common/types.h"

namespace Shader::Backend::SPIRV {

/// Controlled by BB_NATIVE_SHADERS (default 1 = replace verified hot shaders with hand-crafted
/// native Vulkan 1.3 SPIR-V modules after verifying exact Location & Descriptor interface match;
/// 0 = always use GCN-translated SPIR-V).
[[nodiscard]] bool NativeShadersEnabled() noexcept;
[[nodiscard]] bool NativeShadersCustomRange() noexcept;
[[nodiscard]] bool HasNativeShader(u64 pgm_hash) noexcept;
[[nodiscard]] const char* NativeShaderName(u64 pgm_hash) noexcept;
/// Returns true when `pgm_hash` is actively replaced by a native Vulkan 1.3 GLSL shader whose
/// texture sampling uses normalized coordinates (`texture`/`textureLod`) or dynamic `textureSize`
/// rather than fixed native-resolution pixel `texelFetch`, so legacy PS4 GCN `needs_native` flags
/// must not force full-resolution `SceneTargets` proxy resolves.
[[nodiscard]] bool IsNativeProxySafeShader(u64 pgm_hash) noexcept;
[[nodiscard]] u32 NativeShadersMinIdx() noexcept;
[[nodiscard]] u32 NativeShadersMaxIdx() noexcept;
[[nodiscard]] u32 NativeShadersSkipMinIdx() noexcept;
[[nodiscard]] u32 NativeShadersSkipMaxIdx() noexcept;

/// Live Developer Debug bisection & introspection over `kNativeRegistry` (0-based indices;
/// `0xFFFFFFFFu` disables skip range). Changing settings bumps `NativeShaderBisectEpoch()` so
/// `PipelineCache` performs a safe GPU-idle flush at the next frame boundary (0 restarts).
[[nodiscard]] u32 NativeShaderRegistryCount() noexcept;
[[nodiscard]] bool GetNativeShaderEntryInfo(u32 idx_0based, u64& out_hash,
                                            const char*& out_label) noexcept;
void SetLiveNativeShaderBisect(bool enabled, u32 skip_min_0based, u32 skip_max_0based) noexcept;
void GetLiveNativeShaderBisect(bool& out_enabled, u32& out_skip_min_0based,
                               u32& out_skip_max_0based) noexcept;
void TogglePinnedSkip(u32 idx_0based) noexcept;
void SetPinnedSkip(u32 idx_0based, bool pinned) noexcept;
void PinSkipRange(u32 lo_0based, u32 hi_0based) noexcept;
void ClearPinnedSkips() noexcept;
[[nodiscard]] bool IsPinnedSkip(u32 idx_0based) noexcept;
[[nodiscard]] u32 GetPinnedSkipCount() noexcept;
[[nodiscard]] u64 NativeShaderBisectEpoch() noexcept;

/// Looks up `pgm_hash` in the native shader registry, verifies that all Input/Output Locations,
/// interpolation modes, and DescriptorSet/Binding types match `ref_spv` (post-HwInterp), rebases
/// descriptor bindings if needed, and writes the native SPIR-V into `out_spv`.
[[nodiscard]] bool TryReplaceWithNativeShader(u64 pgm_hash, const std::vector<u32>& ref_spv,
                                              std::vector<u32>& out_spv);

/// Returns true if `spv` was produced by a native Vulkan 1.3 GLSL shader replacement (compiled
/// with Khronos glslang, generator tool ID 8, preserved across `spirv-opt`) rather than Sirit's
/// GCN->SPIR-V translator (generator tool ID 0).
[[nodiscard]] bool IsNativeShaderSpirv(std::span<const u32> spv) noexcept;

/// Records whether a created `VkShaderModule` handle holds native-replaced SPIR-V so graphics
/// pipelines can verify exact per-permutation VS replacement before enabling batcher encodings.
void NoteNativeShaderModule(u64 vk_module_handle, bool is_native) noexcept;
[[nodiscard]] bool IsNativeShaderModule(u64 vk_module_handle) noexcept;

/// Returns true for the 50 manifest-verified non-native local-light `Filter\GXLightAcc_*.ppo`
/// shaders (`DSpotLightShadowed1..4`, `DPointLightShadowed3..4`, `DLineLight1..4`, `PointLight*`,
/// `SpotLight*`, `LegacyPointLight*`) whose GCN->SPIR-V module receives the `LightTileBatcher`
/// per-tile `[z_min, z_max]` + `cbLightAccLightParam` offset prologue in `spirv_emit_context.cpp`.
[[nodiscard]] bool IsSpvPatchedLightAccPsHash(u64 pgm_hash) noexcept;

} // namespace Shader::Backend::SPIRV

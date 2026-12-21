// SPDX-License-Identifier: GPL-2.0-or-later
// bbport vulkan: shader modules from SPIR-V.
#pragma once

#include <span>

#include "common/types.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

/// A shader module of `code` (SPIR-V words); the caller destroys it.
vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device);

/// Scans SPIR-V binary for 64-lane wavefront-dependent subgroup ops/built-ins (ballot,
/// shuffle, lane_id, subgroup masks, indexed broadcast). Wave32-safe ops such as
/// OpGroupNonUniformBroadcastFirst (ReadFirstLane) and OpGroupNonUniformQuadBroadcast
/// return false so AMD RDNA graphics stages can run at Wave32.
[[nodiscard]] bool SpirvRequiresWave64(std::span<const u32> code) noexcept;

/// Records a VkShaderModule's Wave64 requirement (called automatically by CompileSPV and
/// explicitly for modules created directly during disk cache warmup).
void NoteShaderModuleSpv(vk::ShaderModule module, std::span<const u32> code) noexcept;

/// Returns whether a previously noted shader module requires Wave64 execution.
[[nodiscard]] bool ShaderModuleRequiresWave64(vk::ShaderModule module) noexcept;

} // namespace Vulkan

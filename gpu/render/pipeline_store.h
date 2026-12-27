// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the pipeline cache on disk (render/blob_store.h). Every translated permutation
// is stored as its SPIR-V ("<program hash>_<index>") and its metadata (the specialization and
// Info, by permutation hash); every pipeline as its key and what recreating it needs. At start
// the pipelines are preloaded (PipelineCache::WarmUp). Entries written by another build or for
// another GPU, or damaged, make the whole cache be rebuilt.
#pragma once

#include <span>
#include <vector>

#include "common/types.h"
#include "render/pipeline.h"

namespace Shader {
struct Info;
struct StageSpecialization;
} // namespace Shader

namespace Vulkan::PipelineStore {

/// Increment the one whose layout changes.
constexpr u32 ShaderBinaryVersion = 26u; // Subgroup GDS append/consume + EarlyFragmentTests + VS Invariant + RADV NMin legacy mul
/// RecipeCatalog (`.bbrc`) only stores `StageSpecialization` (not `InfoPersistent`/`SamplerResource`),
/// so `ShaderMetaVersion` remains 7u to keep all shipped `.bbrc` recipes valid while
/// `ShaderMetaDiskVersion` bumps 7u -> 8u to rebuild cached `.meta` blobs with `SamplerResource::no_lod_bias`.
constexpr u32 ShaderMetaVersion = 7u;     // ImageResource::needs_native (`.bbrc` compatibility)
constexpr u32 ShaderMetaDiskVersion = 8u; // SamplerResource::no_lod_bias (disk `.meta` cache)
static_assert(ShaderMetaDiskVersion > ShaderMetaVersion);
constexpr u32 PipelineKeyVersion = 5u;    // Info layout (ImageResource::needs_native)

void SaveCompute(const ComputePipelineKey& key, const ComputePipeline::SerializationSupport& sdata,
                 bool capture_recipe = true);
void SaveGraphics(const GraphicsPipelineKey& key, u64 hash,
                  const GraphicsPipeline::SerializationSupport& sdata, bool capture_recipe = true);
void SaveShaderMeta(const Shader::Info& info, const Shader::StageSpecialization& spec,
                    u64 perm_hash, size_t perm_idx, bool capture_recipe = true);
void SaveShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx);
void SaveOptShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx);

/// Scans SPIR-V header/entry-point declarations to extract exact user-defined Input/Output
/// Location bitmasks (plus optional `cldist_attr*` and `DescriptorSet 1` motion UBO markers).
void ScanSpirvInterfaceLocations(std::span<const u32> spv, u64& in_mask, u64& out_mask,
                                 bool* out_has_cldist = nullptr,
                                 bool* out_uses_set1 = nullptr) noexcept;

} // namespace Vulkan::PipelineStore

// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the pipeline cache on disk (render/blob_store.h). Every translated permutation
// is stored as its SPIR-V ("<program hash>_<index>") and its metadata (the specialization and
// Info, by permutation hash); every pipeline as its key and what recreating it needs. At start
// the pipelines are preloaded (PipelineCache::WarmUp). Entries written by another build or for
// another GPU, or damaged, make the whole cache be rebuilt.
#pragma once

#include <array>
#include <span>
#include <vector>

#include "common/types.h"
#include "render/pipeline.h"

namespace Shader {
struct Info;
struct Profile;
struct StageSpecialization;
} // namespace Shader

namespace Vulkan::PipelineStore {

/// Increment the one whose layout changes.
constexpr u32 ShaderBinaryVersion = 29u; // Ultrawide EmitUiEdgeStretch full-height 1D gradient banner fix (#101)
/// RecipeCatalog (`.bbrc`) only stores `StageSpecialization` (not `InfoPersistent`/`SamplerResource`),
/// so `ShaderMetaVersion` remains 7u and `PipelineKeyVersion` remains 5u to keep all shipped `.bbrc`
/// recipes valid, while disk-only versions rebuild local cache blobs with exact `spec_digest` checks.
constexpr u32 ShaderMetaVersion = 7u;     // ImageResource::needs_native (`.bbrc` compatibility)
constexpr u32 ShaderMetaDiskVersion = 10u; // Embedded exact disk spec_digest + SamplerResource::no_lod_bias + pure-cube clamp
static_assert(ShaderMetaDiskVersion > ShaderMetaVersion);
constexpr u32 PipelineKeyVersion = 5u;     // Info layout (`.bbrc` compatibility)
constexpr u32 PipelineKeyDiskVersion = 6u; // Per-stage spec_digest verification in disk `.key` blobs
static_assert(PipelineKeyDiskVersion > PipelineKeyVersion);
constexpr u32 ShaderOptDiskRevision = 105u; // Bumped when native shader / optimizer pass revisions change

/// Computes an exact 64-bit FNV-1a digest over `(pgm_hash, hw_stage, sw_stage, uses_paged_buffers,
/// normalized StageSpecialization)` including `paged` buffer bits. Never returns 0 (0 = unset).
[[nodiscard]] u64 ComputeDiskStageDigest(const Shader::Info& info,
                                         const Shader::StageSpecialization& spec,
                                         const Shader::Profile& profile);

void SaveCompute(const ComputePipelineKey& key, const ComputePipeline::SerializationSupport& sdata,
                 u64 stage_spec_digest, bool capture_recipe = true);
void SaveGraphics(const GraphicsPipelineKey& key, u64 hash,
                  const GraphicsPipeline::SerializationSupport& sdata,
                  const std::array<u64, MaxShaderStages>& stage_spec_digests,
                  bool capture_recipe = true);
void SaveShaderMeta(const Shader::Info& info, const Shader::StageSpecialization& spec,
                    u64 perm_hash, size_t perm_idx, u64 spec_digest, bool capture_recipe = true);
void SaveShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx, u64 spec_digest);
void SaveOptShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, size_t perm_idx, u64 spec_digest);

/// Scans SPIR-V header/entry-point declarations to extract exact user-defined Input/Output
/// Location bitmasks (plus optional `cldist_attr*` and `DescriptorSet 1` motion UBO markers).
void ScanSpirvInterfaceLocations(std::span<const u32> spv, u64& in_mask, u64& out_mask,
                                 bool* out_has_cldist = nullptr,
                                 bool* out_uses_set1 = nullptr) noexcept;

} // namespace Vulkan::PipelineStore

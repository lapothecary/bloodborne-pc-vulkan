// SPDX-License-Identifier: GPL-2.0-or-later
// Verify PipelineStore disk-cache hardening invariants:
//   1. Exact disk `spec_digest` binding distinguishes `paged`, `uses_paged_buffers`,
//      `motion_vectors`, and `start` bindings while remaining non-zero and idempotent
//      across serialize/deserialize + NormalizeUnboundDefaults().
//   2. Monotonic `Program::NextFreePermIdx()` / `ReserveDiskPermIdx()` prevents runtime
//      compiles and incremental pre-bakes from overwriting skipped on-disk `perm_idx` slots.
//   3. Disk cache versions remain strictly decoupled from `.bbrc` RecipeCatalog versions.
#include <cassert>
#include <cstdio>

#include "common/serdes.h"
#include "render/pipeline_cache.h"
#include "render/pipeline_store.h"
#include "shader/info.h"
#include "shader/profile.h"
#include "shader/specialization.h"

namespace {

Shader::Info MakeDummyInfo(u64 pgm_hash, Shader::HwStage hw, Shader::SwStage sw,
                           bool uses_paged) {
    Shader::Info info{};
    info.pgm_hash = pgm_hash;
    info.hw_stage = hw;
    info.sw_stage = sw;
    info.uses_paged_buffers = uses_paged;
    Shader::BufferResource b0{};
    b0.is_formatted = false;
    info.buffers.push_back(b0);
    Shader::BufferResource b1{};
    b1.is_formatted = true;
    info.buffers.push_back(b1);
    return info;
}

Shader::StageSpecialization MakeDummySpec(const Shader::Info& info, bool bound0, bool paged0,
                                          bool motion_vs, u32 start_buf) {
    Shader::StageSpecialization spec{};
    spec.info = &info;
    spec.runtime_info.Initialize(info.hw_stage, info.sw_stage);
    if (info.hw_stage == Shader::HwStage::Vertex) {
        spec.runtime_info.hw.vs.motion_vectors = motion_vs;
    }
    spec.start.buffer = start_buf;
    spec.buffers.resize(2);
    if (bound0) {
        spec.bitset.set(0);
        spec.buffers[0].stride = 16;
        spec.buffers[0].paged = paged0 ? 1u : 0u;
    }
    return spec;
}

} // namespace

int main() {
    using namespace Vulkan;

    // 1. Version separation: `.bbrc` stays on (7, 5) while disk cache bumped independently.
    static_assert(PipelineStore::ShaderMetaVersion == 7u);
    static_assert(PipelineStore::PipelineKeyVersion == 5u);
    static_assert(PipelineStore::ShaderMetaDiskVersion > PipelineStore::ShaderMetaVersion);
    static_assert(PipelineStore::PipelineKeyDiskVersion > PipelineStore::PipelineKeyVersion);
    static_assert(PipelineStore::ShaderBinaryVersion >= 27u);

    Shader::Profile profile{};
    profile.paged_buffers = true;

    const auto info_base =
        MakeDummyInfo(0x00000000c6cdba2bULL, Shader::HwStage::Vertex, Shader::SwStage::Vertex,
                      /*uses_paged=*/false);
    const auto info_paged =
        MakeDummyInfo(0x00000000c6cdba2bULL, Shader::HwStage::Vertex, Shader::SwStage::Vertex,
                      /*uses_paged=*/true);

    const auto spec_a = MakeDummySpec(info_base, true, false, false, 0u);
    const auto spec_b_paged = MakeDummySpec(info_base, true, true, false, 0u);
    const auto spec_c_motion = MakeDummySpec(info_base, true, false, true, 0u);
    const auto spec_d_start = MakeDummySpec(info_base, true, false, false, 2u);
    const auto spec_e_unbound = MakeDummySpec(info_base, false, false, false, 0u);

    const u64 d_a = PipelineStore::ComputeDiskStageDigest(info_base, spec_a, profile);
    const u64 d_a_paged_info = PipelineStore::ComputeDiskStageDigest(info_paged, spec_a, profile);
    const u64 d_b = PipelineStore::ComputeDiskStageDigest(info_base, spec_b_paged, profile);
    const u64 d_c = PipelineStore::ComputeDiskStageDigest(info_base, spec_c_motion, profile);
    const u64 d_d = PipelineStore::ComputeDiskStageDigest(info_base, spec_d_start, profile);
    const u64 d_e = PipelineStore::ComputeDiskStageDigest(info_base, spec_e_unbound, profile);

    assert(d_a != 0ULL);
    assert(d_a != d_a_paged_info);
    assert(d_a != d_b);
    assert(d_a != d_c);
    assert(d_a != d_d);
    assert(d_a != d_e);
    assert(d_b != d_c);

    // 2. Round-trip serialization + NormalizeUnboundDefaults() produces bit-identical digest.
    {
        Serialization::Archive ar_out{};
        spec_e_unbound.Serialize(ar_out);
        info_base.Serialize(ar_out);

        Serialization::Archive ar_in{ar_out.TakeOff()};
        Shader::StageSpecialization loaded_spec{};
        Shader::Info loaded_info{};
        assert(loaded_spec.Deserialize(ar_in));
        assert(loaded_info.Deserialize(ar_in));
        loaded_spec.info = &loaded_info;
        loaded_spec.NormalizeUnboundDefaults(profile);

        const u64 d_loaded =
            PipelineStore::ComputeDiskStageDigest(loaded_info, loaded_spec, profile);
        assert(d_loaded == d_e);
    }

    // 3. Monotonic perm_idx reservation never overwrites skipped on-disk slots.
    {
        Program prog{};
        assert(prog.NextFreePermIdx() == 0u);
        prog.InsertPermut(vk::ShaderModule{}, Shader::StageSpecialization{}, 0u, {}, d_a);
        assert(prog.NextFreePermIdx() == 1u);
        assert(prog.modules[0].spec_digest == d_a);

        // Simulate WarmUp seeing perm_idx=4 on disk (skipped standalone entry without opt.spv).
        prog.ReserveDiskPermIdx(4u);
        assert(prog.NextFreePermIdx() == 5u);

        const size_t new_idx = prog.NextFreePermIdx();
        assert(new_idx == 5u);
        prog.InsertPermut(vk::ShaderModule{}, Shader::StageSpecialization{}, new_idx, {}, d_b);
        assert(prog.modules.size() == 6u);
        assert(prog.modules[5].spec_digest == d_b);
        assert(prog.NextFreePermIdx() == 6u);

        // Lower reservation cannot shrink the monotonic high-water mark.
        prog.ReserveDiskPermIdx(2u);
        assert(prog.NextFreePermIdx() == 6u);
    }

    std::printf("PASS: pipeline-store-integrity-test (digest=0x%016llx, all invariants verified)\n",
                static_cast<unsigned long long>(d_a));
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan Hardware RT Tests for
// `VkRtAccelManager` (`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`):
//   1. Pure-CPU ABI & math tests:
//        - `RtInstanceMeta` 64 B / 16 B alignment & exact field offsets, `RtDebugUbo` 96 B.
//        - `RtDeferredDeletionQueue` strict `gpu_timeline` retirement (0 premature frees, full drain).
//        - `SelectRtExclusiveLod` strict single-LOD exclusivity (LOD 0 priority, never double LOD).
//        - `ComputeShadowTerminatorOffsetCpu` (Estevez/Chiang/Kulla 2019: flat == 0, vertices == 0,
//          convex sphere midpoint pushes outward to smooth surface, concave valley == 0).
//        - `ParseHwRtEnabledEnv` (`BB_HW_RT=0` kill-switch contract).
//   2. `spirv-val --target-env vulkan1.3` validation of `RT_BVH_DEBUG_COMP` &
//      `RT_BVH_DEBUG_BLIT_FRAG`, plus strict SPIR-V opcode guard (`0 OpImageFetch` proxy-res safe).
//   3. Live Vulkan Hardware RT GPU test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Static BLAS build + `VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR` Compaction
//        - Dynamic Skinned BLAS (`ALLOW_UPDATE`) build + in-place `eUpdate` Refit
//        - TLAS build -> `rayQueryEXT` compute trace verifying opaque hit, alpha-cutout
//          CandidateTriangle pass-through (transparent texel -> background hit, opaque texel ->
//          cutout stop), and post-Refit moved geometry hit
//        - `ReleaseDisabledTargets()` -> strictly `0 B` VRAM!

#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "bbgpu/shaders/gpu_skinning_comp.h"
#include "bbgpu/shaders/rt_bvh_debug_blit_frag.h"
#include "bbgpu/shaders/rt_bvh_debug_comp.h"
#include "bbgpu/shaders/rt_omm_bake_comp.h"
#include "render/gpu_skinning_types.h"
#include "render/rt_accel_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/static_mesh_registry_types.h"
#include "render/vk_rt_accel.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContractsAndMath() {
    static_assert(sizeof(RtInstanceMeta) == 64u);
    static_assert(alignof(RtInstanceMeta) == 16u);
    static_assert(sizeof(RtDebugUbo) == 112u);
    static_assert(alignof(RtDebugUbo) == 16u);
    static_assert(sizeof(RtOmmBakePush) == 80u);

    // OMM subdivision level heuristic
    assert(SelectRtOmmSubdivLevel(0u, 12u) == 0u);
    assert(SelectRtOmmSubdivLevel(100u, 1u) == 0u);
    assert(SelectRtOmmSubdivLevel(100u, 2u) == 2u);
    assert(SelectRtOmmSubdivLevel(100u, 12u) == 3u);
    assert(SelectRtOmmSubdivLevel(4096u, 12u) == 3u);
    assert(SelectRtOmmSubdivLevel(4097u, 12u) == 2u);

    // 1. `BB_HW_RT=0` kill-switch parser
    assert(ParseHwRtEnabledEnv(nullptr));
    assert(ParseHwRtEnabledEnv(""));
    assert(ParseHwRtEnabledEnv("1"));
    assert(!ParseHwRtEnabledEnv("0"));

    // 2. Strict single-LOD exclusivity (LOD 0 priority, never multiple LODs)
    assert(SelectRtExclusiveLod(0u) == 0xFFu);
    assert(SelectRtExclusiveLod(0b001u) == 0u);
    assert(SelectRtExclusiveLod(0b011u) == 0u);
    assert(SelectRtExclusiveLod(0b111u) == 0u);
    assert(SelectRtExclusiveLod(0b110u) == 1u);
    assert(SelectRtExclusiveLod(0b010u) == 1u);
    assert(SelectRtExclusiveLod(0b100u) == 2u);

    // 3. `RtDeferredDeletionQueue` strict `gpu_timeline` retirement (0 premature frees)
    {
        RtDeferredDeletionQueue<int> q;
        q.Enqueue(10u, 100);
        q.Enqueue(20u, 200);
        q.Enqueue(15u, 150);
        assert(q.Size() == 3u);

        std::vector<int> freed;
        u64 completed_tick = 9u;
        assert(q.Drain([&](u64 t) { return t <= completed_tick; },
                       [&](int v) { freed.push_back(v); }) == 0u);
        assert(q.Size() == 3u && freed.empty());

        completed_tick = 15u;
        assert(q.Drain([&](u64 t) { return t <= completed_tick; },
                       [&](int v) { freed.push_back(v); }) == 2u);
        assert(q.Size() == 1u && freed.size() == 2u);
        assert(freed[0] == 100 && freed[1] == 150);

        completed_tick = 20u;
        assert(q.Drain([&](u64 t) { return t <= completed_tick; },
                       [&](int v) { freed.push_back(v); }) == 1u);
        assert(q.Empty() && freed.size() == 3u && freed[2] == 200);
    }

    // 4. Shadow Terminator Geometry Offset (Estevez / Chiang / Kulla 2019)
    {
        // Flat triangle: offset must be strictly 0 everywhere.
        const std::array<float, 3> p0{0.0f, 0.0f, 0.0f};
        const std::array<float, 3> p1{2.0f, 0.0f, 0.0f};
        const std::array<float, 3> p2{0.0f, 2.0f, 0.0f};
        const std::array<float, 3> nz{0.0f, 0.0f, 1.0f};
        const auto flat_off = ComputeShadowTerminatorOffsetCpu(p0, p1, p2, nz, nz, nz, 0.33f, 0.33f);
        assert(std::fabs(flat_off[0]) < 1e-6f && std::fabs(flat_off[1]) < 1e-6f &&
               std::fabs(flat_off[2]) < 1e-6f);

        // Convex unit-sphere arc across theta = +-30 deg: midpoint chord lies at y = cos(30 deg),
        // true sphere lies at y = 1.0. Offset with alpha = 0.5 must push strictly outward (+Y)
        // toward y ~= 1.0 and vanish cleanly at vertices (C^0 edge continuity).
        const float th = 0.5235987756f; // 30 deg
        const float s = std::sin(th);
        const float c = std::cos(th);
        const std::array<float, 3> sp0{-s, c, 0.0f};
        const std::array<float, 3> sp1{ s, c, 0.0f};
        const std::array<float, 3> sp2{0.0f, c, s};
        const std::array<float, 3> sn0{-s, c, 0.0f};
        const std::array<float, 3> sn1{ s, c, 0.0f};
        const std::array<float, 3> sn2{0.0f, c, s};

        // Vertex check: bary (u=0, v=0) -> P == sp0 -> offset == 0
        const auto v0_off = ComputeShadowTerminatorOffsetCpu(sp0, sp1, sp2, sn0, sn1, sn2, 0.0f, 0.0f);
        assert(std::fabs(v0_off[0]) < 1e-6f && std::fabs(v0_off[1]) < 1e-6f &&
               std::fabs(v0_off[2]) < 1e-6f);

        // Midpoint of sp0-sp1 edge (u=0.5, v=0.0): pushes strictly along +Y toward sphere surface!
        const auto mid_off = ComputeShadowTerminatorOffsetCpu(sp0, sp1, sp2, sn0, sn1, sn2, 0.5f, 0.0f, 0.5f);
        assert(std::fabs(mid_off[0]) < 1e-5f);
        assert(mid_off[1] > 0.08f && mid_off[1] < 0.16f);
        assert(std::fabs((c + mid_off[1]) - 1.0f) < 0.03f);

        // Concave valley (inward normals): clamped strictly to 0 (no inward sinking).
        const std::array<float, 3> in0{ s, -c, 0.0f};
        const std::array<float, 3> in1{-s, -c, 0.0f};
        const std::array<float, 3> in2{0.0f, -c, -s};
        const auto conc_off = ComputeShadowTerminatorOffsetCpu(sp0, sp1, sp2, in0, in1, in2, 0.5f, 0.0f, 0.5f);
        assert(std::fabs(conc_off[0]) < 1e-6f && std::fabs(conc_off[1]) < 1e-6f &&
               std::fabs(conc_off[2]) < 1e-6f);
    }

    // 5. Debug mode clamp (`Off = 0 .. 7`)
    assert(BbSettings::ClampRtBvhDebugMode(-1) == 0);
    assert(BbSettings::ClampRtBvhDebugMode(0) == 0);
    assert(BbSettings::ClampRtBvhDebugMode(5) == 5);
    assert(BbSettings::ClampRtBvhDebugMode(6) == 6);
    assert(BbSettings::ClampRtBvhDebugMode(7) == 7);
    assert(BbSettings::ClampRtBvhDebugMode(99) == 7);

    // 6. Stage 2B coverage contracts: 256 submesh cap, dynamic RT SPX filter, and
    //    `kGpuSkinFlagRigidNrmW` multi-bone rigid `<Obj>` skinning (doors/gates/clockface).
    static_assert(kMaxSubmeshesPerEntity == 256u);
    assert(IsRtExcludedDynamicSpx(u"GXFlver_Grass_Wind", 18u));
    assert(IsRtExcludedDynamicSpx(u"GXFlver_WaterSurface", 20u));
    assert(IsRtExcludedDynamicSpx(u"GXFlver_SOPos_Fog", 17u));
    assert(IsRtExcludedDynamicSpx(u"GXFlver_Ghost_Phantom", 21u));
    assert(IsRtExcludedDynamicSpx(u"GXFlver_Blood_Decal", 19u));
    assert(IsRtExcludedDynamicSpx(u"GXFlver_Smoke_ZFeather", 22u));
    assert(!IsRtExcludedDynamicSpx(u"GXFlver_SkinSSSIbl_Bloody", 25u));
    assert(!IsRtExcludedDynamicSpx(u"GXFlver_HairSSSIbl_Bloody_Cm", 28u));
    assert(!IsRtExcludedDynamicSpx(u"GXFlver_ColDifSpcBumpIbl_Bloody_Df_Cloth", 40u));
    assert(!IsRtExcludedDynamicSpx(u"GXFlver_ColDifSpcBump_Snow", 26u));

    {
        struct RigidVtx {
            float pos[3];
            u8 nrm[4]; // xyz = (u8 - 127)/127, w = rigid bone index
        };
        static_assert(sizeof(RigidVtx) == 16u);
        const RigidVtx vtx[2] = {
            {{1.0f, 0.0f, 0.0f}, {127u, 254u, 127u, 0u}}, // bone 0 (+Y normal)
            {{0.0f, 2.0f, 0.0f}, {254u, 127u, 127u, 1u}}, // bone 1 (+X normal)
        };
        GpuSkinBone3x4 bones[2]{};
        // Bone 0: translate (+10, +20, +30)
        bones[0].row0[0] = 1.0f;
        bones[0].row0[3] = 10.0f;
        bones[0].row1[1] = 1.0f;
        bones[0].row1[3] = 20.0f;
        bones[0].row2[2] = 1.0f;
        bones[0].row2[3] = 30.0f;
        // Bone 1: 90-deg CCW rotation around Z (x' = -y, y' = x) + translate (-5, 0, +4)
        bones[1].row0[0] = 0.0f;
        bones[1].row0[1] = -1.0f;
        bones[1].row0[3] = -5.0f;
        bones[1].row1[0] = 1.0f;
        bones[1].row1[1] = 0.0f;
        bones[1].row2[2] = 1.0f;
        bones[1].row2[3] = 4.0f;

        GpuSkinDispatchTask task{};
        task.vertex_count = 2u;
        task.bone_base_idx = 0u;
        task.bone_count = 2u;
        task.strides_packed = 16u;
        task.attr_pack0 = (0u) | (12u << 8u);
        task.attr_pack1 = kGpuSkinFlagRigidNrmW << 16u;

        const GpuSkinnedVertex out0 =
            SkinVertexReferenceCpu(reinterpret_cast<const u8*>(vtx), nullptr, 0u, task, bones, 2u);
        const GpuSkinnedVertex out1 =
            SkinVertexReferenceCpu(reinterpret_cast<const u8*>(vtx), nullptr, 1u, task, bones, 2u);
        assert(std::fabs(out0.pos[0] - 11.0f) < 1e-4f);
        assert(std::fabs(out0.pos[1] - 20.0f) < 1e-4f);
        assert(std::fabs(out0.pos[2] - 30.0f) < 1e-4f);
        assert(std::fabs(out1.pos[0] - (-7.0f)) < 1e-4f);
        assert(std::fabs(out1.pos[1] - 0.0f) < 1e-4f);
        assert(std::fabs(out1.pos[2] - 4.0f) < 1e-4f);
    }

    // 7. Stage 2B ClothXPBD live CPU VB provider layout (`cloth_vb_prov + 0x48` `0x1049fb6`/`0x104a6c4`)
    {
        u8 fake_p40[0x80]{};
        u8 fake_prov[0x80]{};
        u8 fake_gpu_buf_1[0x48]{};
        alignas(16) u8 fake_cpu_vb_1[19400]{};
        fake_cpu_vb_1[0] = 0x5Au;

        void* gpu_vec[3] = {nullptr, fake_gpu_buf_1, nullptr};
        const GpuSkinClothCpuVbEntry cpu_vec[1] = {
            GpuSkinClothCpuVbEntry{1u, static_cast<u32>(sizeof(fake_cpu_vb_1)), fake_cpu_vb_1},
        };
        fake_p40[0x6au] = 1u;
        const u8* prov_ptr = fake_prov;
        std::memcpy(fake_p40 + 0x38u, &prov_ptr, sizeof(prov_ptr));
        void* const* g_beg = gpu_vec;
        void* const* g_end = gpu_vec + 3;
        std::memcpy(fake_prov + 0x20u, &g_beg, sizeof(g_beg));
        std::memcpy(fake_prov + 0x28u, &g_end, sizeof(g_end));
        const GpuSkinClothCpuVbEntry* c_beg = cpu_vec;
        const GpuSkinClothCpuVbEntry* c_end = cpu_vec + 1;
        std::memcpy(fake_prov + 0x48u, &c_beg, sizeof(c_beg));
        std::memcpy(fake_prov + 0x50u, &c_end, sizeof(c_end));

        const GpuSkinClothVbProvider prov = ResolveGpuSkinClothVbProviderFromHook(
            fake_p40, [](const void* p) noexcept { return p != nullptr; });
        assert(!prov.IsSubmeshCloth(0u));
        assert(prov.IsSubmeshCloth(1u));
        assert(!prov.IsSubmeshCloth(2u));
        const void* got_ptr = nullptr;
        u32 got_bytes = 0u;
        assert(!prov.GetSubmeshCpuVb(0u, got_ptr, got_bytes));
        assert(prov.GetSubmeshCpuVb(1u, got_ptr, got_bytes));
        assert(got_ptr == fake_cpu_vb_1);
        assert(got_bytes == sizeof(fake_cpu_vb_1));
    }

    std::printf("[rt-accel-test] Pure CPU ABI, deferred deletion, LOD exclusivity, Stage 2B rigid/cloth/SPX & Shadow Terminator PASS\n");
}

static void CheckSpirvShader(const u32* words, size_t word_count, const char* name) {
    assert(word_count > 5u);
    assert(words[0] == 0x07230203u); // SPIR-V magic

    // Strict proxy-resolution guard: 0 `OpImageFetch` (opcode 95) allowed!
    constexpr u16 kOpImageFetch = 95u;
    size_t idx = 5u;
    u32 fetch_count = 0u;
    while (idx < word_count) {
        const u32 hdr = words[idx];
        const u32 len = hdr >> 16u;
        const u16 op = static_cast<u16>(hdr & 0xFFFFu);
        assert(len >= 1u && idx + len <= word_count);
        if (op == kOpImageFetch) {
            ++fetch_count;
        }
        idx += len;
    }
    assert(fetch_count == 0u);

#ifndef _WIN32
    // Validate with `spirv-val --target-env vulkan1.3` when installed on host.
    if (std::system("command -v spirv-val >/dev/null 2>&1") == 0) {
        const auto tmp = std::filesystem::temp_directory_path() / (std::string(name) + ".spv");
        {
            std::ofstream ofs(tmp, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(words),
                      static_cast<std::streamsize>(word_count * sizeof(u32)));
        }
        const std::string cmd = "spirv-val --target-env vulkan1.3 \"" + tmp.string() + "\"";
        const int rc = std::system(cmd.c_str());
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        assert(rc == 0);
    }
#endif
}

static void TestSpirvValidationAndOpcodeGuard() {
    CheckSpirvShader(GPU_SKINNING_COMP, std::size(GPU_SKINNING_COMP), "gpu_skinning_comp");
    CheckSpirvShader(RT_BVH_DEBUG_COMP, std::size(RT_BVH_DEBUG_COMP), "rt_bvh_debug_comp");
    CheckSpirvShader(RT_BVH_DEBUG_BLIT_FRAG, std::size(RT_BVH_DEBUG_BLIT_FRAG),
                     "rt_bvh_debug_blit_frag");
    CheckSpirvShader(RT_OMM_BAKE_COMP, std::size(RT_OMM_BAKE_COMP), "rt_omm_bake_comp");
    std::printf("[rt-accel-test] spirv-val --target-env vulkan1.3 (gpu_skinning + rt_bvh_debug + blit + rt_omm_bake + 0 OpImageFetch guard) PASS\n");
}

static void TestLiveVulkanHardwareRt() {
    const char* layers = std::getenv("VK_INSTANCE_LAYERS");
    const bool validation = (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
    Vulkan::Instance instance(0, validation);
    Vulkan::Scheduler scheduler(instance);
    Vulkan::Runtime runtime(instance, scheduler);
    Vulkan::VkRtAccelManager rt(instance, scheduler, runtime);

    // 1. Lazy zero-cost invariant before any activation: 0 B VRAM allocated.
    assert(rt.TotalAllocatedVramBytes() == 0u);

    const auto rep = rt.RunGpuSelfTest();
    if (rep.skipped_no_hw_rt) {
        std::printf("[rt-accel-test] Live GPU RT self-test SKIPPED (non-RT GPU or BB_HW_RT=0)\n");
        return;
    }

    if (!rep.passed) {
        std::fprintf(stderr, "[rt-accel-test] FAIL: %s (uncomp=%llu comp=%llu hit=%d cut_pass=%d "
                             "cut_stop=%d refit=%d vram_after=%llu)\n",
                     rep.failure_reason.c_str(),
                     static_cast<unsigned long long>(rep.uncompacted_blas_bytes),
                     static_cast<unsigned long long>(rep.compacted_blas_bytes),
                     rep.hit_opaque ? 1 : 0, rep.cutout_transparent_passed_through ? 1 : 0,
                     rep.cutout_opaque_stopped ? 1 : 0, rep.refit_distance_updated ? 1 : 0,
                     static_cast<unsigned long long>(rep.vram_after_release_bytes));
        assert(rep.passed);
    }

    assert(rep.uncompacted_blas_bytes > 0u);
    assert(rep.compacted_blas_bytes > 0u && rep.compacted_blas_bytes <= rep.uncompacted_blas_bytes);
    assert(rep.hit_opaque);
    assert(rep.cutout_transparent_passed_through);
    assert(rep.cutout_opaque_stopped);
    assert(rep.refit_distance_updated);
    if (instance.IsOpacityMicromapSupported()) {
        assert(rep.omm_tested);
        assert(rep.omm_passed);
        assert(rep.omm_anyhit_invocations_on_known == 0u);
        assert(rep.omm_bytes > 0u);
    }
    assert(rep.vram_after_release_bytes == 0u);

    std::printf(
        "[rt-accel-test] Live Vulkan HW RT GPU self-test (Static BLAS %llu -> %llu B compacted, "
        "Cutout pass-through + stop, Dynamic BLAS Refit update, OMM=%s [%llu B, 0 any-hit], 0 B release) PASS\n",
        static_cast<unsigned long long>(rep.uncompacted_blas_bytes),
        static_cast<unsigned long long>(rep.compacted_blas_bytes),
        rep.omm_tested ? (rep.omm_passed ? "PASS" : "FAIL") : "SKIP",
        static_cast<unsigned long long>(rep.omm_bytes));
}

int main() {
    TestPureCpuContractsAndMath();
    TestSpirvValidationAndOpcodeGuard();
    TestLiveVulkanHardwareRt();
    std::printf("[rt-accel-test] ALL PASS\n");
    return 0;
}

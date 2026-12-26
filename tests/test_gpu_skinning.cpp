// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3 (v1.3.8) Step 3.1 unit & live Vulkan compute tests for GPU Compute Skinning:
//   1. BB_GPU_SKINNING env parser (default Off = 0 in Step 3.1, explicit 1 = Active, 2 = Audit)
//   2. Compact VRAM profile (`<= 6.5 GiB` tight VRAM vs full pool) & std430 ABI `static_assert`
//      (GpuSkinnedVertex = 32 B with pos@0, GpuSkinDispatchTask = 64 B, GpuSkinBone3x4 = 48 B)
//   3. `GpuSkinSlotAllocator` deterministic `curr/prev` ping-pong, distinct entity identity
//      (zero `occurrence` collision), gap-frame `prev_valid=false`, and coalescing retirement
//   4. `GpuSkinningSeqRing<16>` exact `seq`-indexed handoff (zero lag, zero drops)
//   5. `spirv-val --target-env vulkan1.3` validation of `GPU_SKINNING_COMP`
//   6. Live Vulkan compute execution of `GPU_SKINNING_COMP` vs `SkinVertexReferenceCpu` (< 1e-5 pos,
//      < 5e-5 nrm/tan) across 4 simultaneous FLVER2 layouts in a single batched dispatch:
//        - Task 0: 1-stream 44 B, U8x4 bone indices (1/2/3/4-bone blends, +/- tangent signs)
//        - Task 1: 1-stream 48 B, U16x4 bone indices (320-bone boss skeleton indexing > 255)
//        - Task 2: 2-stream [20 B, 28 B], U8x4 bone indices (Pos/Nrm/Tan in S0, BoneI/W in S1)
//        - Task 3: 2-stream [12 B, 32 B], U16x4 bone indices, no tangent + OOB bone clamp + canary

#include <algorithm>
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
#include "buffers/buffer.h"
#include "render/gpu_skinning_types.h"
#include "render/scheduler.h"
#include "render/vk_gpu_skinning.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"

using namespace Vulkan;

static u8 EncodeSignedU8(float v) noexcept {
    const int q = static_cast<int>(std::lround(std::clamp(v, -1.0f, 1.0f) * 127.0f + 127.0f));
    return static_cast<u8>(std::clamp(q, 0, 255));
}

static u32 PackU8x4(u8 a, u8 b, u8 c, u8 d) noexcept {
    return static_cast<u32>(a) | (static_cast<u32>(b) << 8u) | (static_cast<u32>(c) << 16u) |
           (static_cast<u32>(d) << 24u);
}

static GpuSkinBone3x4 MakeRigidBone(float rx, float ry, float rz, float tx, float ty,
                                    float tz) noexcept {
    const float cx = std::cos(rx), sx = std::sin(rx);
    const float cy = std::cos(ry), sy = std::sin(ry);
    const float cz = std::cos(rz), sz = std::sin(rz);
    // R = Rz * Ry * Rx
    GpuSkinBone3x4 b{};
    b.row0[0] = cz * cy;
    b.row0[1] = cz * sy * sx - sz * cx;
    b.row0[2] = cz * sy * cx + sz * sx;
    b.row0[3] = tx;
    b.row1[0] = sz * cy;
    b.row1[1] = sz * sy * sx + cz * cx;
    b.row1[2] = sz * sy * cx - cz * sx;
    b.row1[3] = ty;
    b.row2[0] = -sy;
    b.row2[1] = cy * sx;
    b.row2[2] = cy * cx;
    b.row2[3] = tz;
    return b;
}

static void TestEnvVramAndAbi() {
    // Default Off in Step 3.1 (0 B VRAM / 0.000 ms CPU/GPU).
    assert(ParseGpuSkinningModeString(nullptr) == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("0") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("off") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("false") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("bogus") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("1") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("on") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("active") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("2") == GpuSkinningMode::Audit);
    assert(ParseGpuSkinningModeString("audit") == GpuSkinningMode::Audit);
    assert(ParseGpuSkinningModeString("dryrun") == GpuSkinningMode::Audit);

    // Compact (<= 6.5 GiB) vs Full VRAM profiles.
    const auto full = ComputeGpuSkinningPoolProfile(false);
    const auto compact = ComputeGpuSkinningPoolProfile(true);
    assert(!full.tight_vram && full.max_vertices == 524'288u && full.max_tasks == 2'048u &&
           full.max_bones == 16'384u);
    assert(compact.tight_vram && compact.max_vertices == 262'144u && compact.max_tasks == 1'024u &&
           compact.max_bones == 8'192u);
    assert(full.PingPongVramBytes() == 32ULL * 1024ULL * 1024ULL);
    assert(compact.PingPongVramBytes() == 16ULL * 1024ULL * 1024ULL);
    assert(compact.TotalBudgetBytes() < 20ULL * 1024ULL * 1024ULL);
    assert(full.TotalBudgetBytes() < 40ULL * 1024ULL * 1024ULL);
    assert(compact.TotalBudgetBytes() < full.TotalBudgetBytes());

    // Sealed ABI checks (shared across G-Buffer, Shadows, Character MV, and v1.3.9 RT BLAS).
    static_assert(sizeof(GpuSkinnedVertex) == 32u);
    static_assert(alignof(GpuSkinnedVertex) == 16u);
    static_assert(offsetof(GpuSkinnedVertex, pos) == 0u);
    static_assert(sizeof(GpuSkinDispatchTask) == 64u);
    static_assert(alignof(GpuSkinDispatchTask) == 16u);
    static_assert(sizeof(GpuSkinBone3x4) == 48u);
    static_assert(sizeof(GpuSkinPushConstants) == 32u);
    static_assert(sizeof(GpuSkinStatsGpu) == 32u);

    // Snorm16x2 pack/unpack accuracy check (< 3.1e-5 per axis).
    const u32 p = PackSnorm2x16Cpu(0.57735027f, -0.81649658f);
    float ux = 0.0f, uy = 0.0f;
    UnpackSnorm2x16Cpu(p, ux, uy);
    assert(std::fabs(ux - 0.57735027f) < 3.5e-5f);
    assert(std::fabs(uy - (-0.81649658f)) < 3.5e-5f);

    std::printf("[test_gpu_skinning] 1. Env/VRAM/ABI PASS (compact=%.1f MiB, full=%.1f MiB)\n",
                static_cast<double>(compact.TotalBudgetBytes()) / (1024.0 * 1024.0),
                static_cast<double>(full.TotalBudgetBytes()) / (1024.0 * 1024.0));
}

static void TestSlotAllocatorAndSeqRing() {
    GpuSkinSlotAllocator alloc(1000u, /*retire_grace_frames=*/4u);

    // Two identical enemy models (same modelRes & meshIdx, distinct GXModelIns*) -> distinct slots!
    const GpuSkinEntityKey enemy_a{0x10001000ULL, 0x20002000ULL, 0u, 300u};
    const GpuSkinEntityKey enemy_b{0x10005000ULL, 0x20002000ULL, 0u, 300u};
    const GpuSkinEntityKey weapon{0x10009000ULL, 0x20004000ULL, 1u, 400u};

    const auto a1 = alloc.Acquire(enemy_a, 1u);
    const auto b1 = alloc.Acquire(enemy_b, 1u);
    const auto w1 = alloc.Acquire(weapon, 1u);
    assert(a1.ok && !a1.prev_valid && a1.vtx_offset == 0u);
    assert(b1.ok && !b1.prev_valid && b1.vtx_offset == 300u);
    assert(w1.ok && !w1.prev_valid && w1.vtx_offset == 600u);
    assert(a1.slot_id != b1.slot_id && b1.slot_id != w1.slot_id);
    assert(alloc.UsedVertices() == 1000u && alloc.FreeRangeCount() == 0u);

    // Pool full -> clean OverBudget failure.
    const GpuSkinEntityKey overflow{0x1000d000ULL, 0x20002000ULL, 0u, 10u};
    assert(!alloc.Acquire(overflow, 1u).ok);

    // Consecutive frame 2: `prev_valid == true` and exact same `vtx_offset` & `slot_id`.
    const auto a2 = alloc.Acquire(enemy_a, 2u);
    assert(a2.ok && a2.prev_valid && a2.slot_id == a1.slot_id && a2.vtx_offset == a1.vtx_offset);

    // Gap frame 4 (enemy_a skipped frame 3): `prev_valid == false` (no stale velocity jump!).
    const auto a4 = alloc.Acquire(enemy_a, 4u);
    assert(a4.ok && !a4.prev_valid && a4.slot_id == a1.slot_id && a4.vtx_offset == a1.vtx_offset);

    // Frame 6: enemy_b & weapon unseen since frame 1 (6 - 1 = 5 > grace 4) -> retired & coalesced!
    const u32 retired1 = alloc.RetireStale(6u);
    assert(retired1 == 2u);
    assert(alloc.UsedVertices() == 300u);
    assert(alloc.ActiveSlotCount() == 1u);
    assert(alloc.FreeRangeCount() == 1u); // [300, 700) coalesced cleanly!

    // Frame 10: enemy_a unseen since frame 4 (10 - 4 = 6 > 4) -> 100% pool reclaimed into 1 block.
    const u32 retired2 = alloc.RetireStale(10u);
    assert(retired2 == 1u);
    assert(alloc.UsedVertices() == 0u);
    assert(alloc.ActiveSlotCount() == 0u);
    assert(alloc.FreeRangeCount() == 1u);
    assert(alloc.TotalAllocs() == 3u && alloc.TotalRetires() == 3u);

    // Re-allocating full 1000-vertex block succeeds (proves zero fragmentation leak).
    const GpuSkinEntityKey boss{0x30000000ULL, 0x40000000ULL, 0u, 1000u};
    const auto boss_acq = alloc.Acquire(boss, 11u);
    assert(boss_acq.ok && !boss_acq.prev_valid && boss_acq.vtx_offset == 0u);

    // Seq-sync ring test: 3-frame CPU-1 lookahead delivers exact matching `seq`, never FIFO lag.
    struct DummySnap {
        u64 seq{0u};
        u32 payload{0u};
    };
    GpuSkinningSeqRing<DummySnap, 16u> ring;
    const u64 s1 = ring.Publish(DummySnap{0u, 101u});
    const u64 s2 = ring.Publish(DummySnap{0u, 202u});
    const u64 s3 = ring.Publish(DummySnap{0u, 303u});
    assert(s1 == 1u && s2 == 2u && s3 == 3u);
    // Fetch s2 out-of-order, then s1, then s3; duplicate fetch returns nullopt.
    auto f2 = ring.FetchBySeq(s2);
    assert(f2.has_value() && f2->payload == 202u && f2->seq == s2);
    assert(!ring.FetchBySeq(s2).has_value());
    auto f1 = ring.FetchBySeq(s1);
    auto f3 = ring.FetchBySeq(s3);
    assert(f1.has_value() && f1->payload == 101u);
    assert(f3.has_value() && f3->payload == 303u);
    assert(!ring.FetchBySeq(0u).has_value());
    assert(!ring.FetchBySeq(999u).has_value());

    std::printf("[test_gpu_skinning] 2. SlotAllocator (curr/prev + coalescing) & SeqRing<16> PASS\n");
}

static void TestPerSubmeshXpbdClothFilter() {
    auto sane = [](const void* p) noexcept -> bool { return p != nullptr; };

    // Construct synthetic GXModelIns -> p490 -> p40 -> cloth_vb_prov -> vector<void*>
    // mirroring exact eboot.bin offsets (`0xfd4710 -> 0x104a2b0 -> 0x10498d0`).
    alignas(16) std::array<u8, 0x540u> model_ins{};
    alignas(16) std::array<u8, 0x80u> p490{};
    alignas(16) std::array<u8, 0x80u> p40{};
    alignas(16) std::array<u8, 0x40u> cloth_vb_prov{};
    int dummy_cloth_vb_obj = 42;
    std::array<void*, 4> cloth_slots = {
        nullptr,             // group_sub_idx 0: Hunter torso/head -> NOT cloth (GPU-skinned!)
        &dummy_cloth_vb_obj, // group_sub_idx 1: Hunter cape/coat -> IS ClothXPBD (legacy!)
        nullptr,             // group_sub_idx 2: Hunter boots/gloves -> NOT cloth (GPU-skinned!)
        &dummy_cloth_vb_obj, // group_sub_idx 3: secondary cloth flap -> IS ClothXPBD (legacy!)
    };

    *reinterpret_cast<const u8**>(model_ins.data() + 0x490u) = p490.data();
    *reinterpret_cast<const u8**>(p490.data() + 0x40u) = p40.data();
    p40[0x6au] = 1u;
    *reinterpret_cast<const u8**>(p40.data() + 0x38u) = cloth_vb_prov.data();
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x20u) = cloth_slots.data();
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x28u) =
        cloth_slots.data() + cloth_slots.size();

    // Active per-submesh cloth provider: cloth submeshes filtered out, body submeshes kept!
    const GpuSkinClothVbProvider active = ResolveGpuSkinClothVbProvider(model_ins.data(), sane);
    assert(active.count == 4u);
    assert(!active.IsSubmeshCloth(0u)); // Body -> GPU-skinned
    assert(active.IsSubmeshCloth(1u));  // Cape -> ClothXPBD fallback
    assert(!active.IsSubmeshCloth(2u)); // Boots -> GPU-skinned
    assert(active.IsSubmeshCloth(3u));  // Flap -> ClothXPBD fallback
    assert(!active.IsSubmeshCloth(4u)); // Out of vector range -> safe non-cloth
    assert(!active.IsSubmeshCloth(99u));

    // Disabled p40[0x6a] == 0 -> no submesh rejected as cloth.
    p40[0x6au] = 0u;
    const GpuSkinClothVbProvider disabled = ResolveGpuSkinClothVbProvider(model_ins.data(), sane);
    assert(disabled.count == 0u && !disabled.IsSubmeshCloth(1u));

    // Null cloth_vb_prov (`0xfd4744: test rdi, rdi; je return 0`) -> safe non-cloth.
    p40[0x6au] = 1u;
    *reinterpret_cast<const u8**>(p40.data() + 0x38u) = nullptr;
    const GpuSkinClothVbProvider null_prov = ResolveGpuSkinClothVbProvider(model_ins.data(), sane);
    assert(null_prov.count == 0u && !null_prov.IsSubmeshCloth(1u));

    // Corrupted end < begin or count > 512 -> safe non-cloth (0 crashes).
    *reinterpret_cast<const u8**>(p40.data() + 0x38u) = cloth_vb_prov.data();
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x20u) = cloth_slots.data() + 3u;
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x28u) = cloth_slots.data() + 1u;
    assert(ResolveGpuSkinClothVbProvider(model_ins.data(), sane).count == 0u);

    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x20u) = cloth_slots.data();
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x28u) =
        cloth_slots.data() + (kGpuSkinMaxClothSubmeshes + 1u);
    assert(ResolveGpuSkinClothVbProvider(model_ins.data(), sane).count == 0u);

    // Null p490 (enemy without cloth) -> non-cloth.
    *reinterpret_cast<const u8**>(model_ins.data() + 0x490u) = nullptr;
    assert(ResolveGpuSkinClothVbProvider(model_ins.data(), sane).count == 0u);

    // Class-agnostic `ClassifyGpuSkinCustomHook` (`0x224df10` `emit_params + 0x20`):
    //   1) `custom_hook == nullptr` -> `None` (standard rigid/skinned model)
    //   2) `hook_vtbl == cloth_vtbl` -> `XpbdCloth` + per-submesh `ResolveGpuSkinClothVbProviderFromHook`
    //   3) `hook_vtbl != cloth_vtbl` -> `OtherDeform` (`p498` / `ChrMake` / `FaceGen` fallback)
    constexpr u64 kClothVtbl = 0x00000008052f54b0ULL;
    constexpr u64 kDeformVtbl = 0x00000008053a9990ULL;

    const auto h_none = ClassifyGpuSkinCustomHook(nullptr, kClothVtbl, sane);
    assert(h_none.kind == GpuSkinCustomHookKind::None);
    assert(h_none.cloth_provider.count == 0u && !h_none.cloth_provider.IsSubmeshCloth(1u));

    *reinterpret_cast<u64*>(p40.data()) = kClothVtbl;
    p40[0x6au] = 1u;
    *reinterpret_cast<const u8**>(p40.data() + 0x38u) = cloth_vb_prov.data();
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x20u) = cloth_slots.data();
    *reinterpret_cast<void* const**>(cloth_vb_prov.data() + 0x28u) =
        cloth_slots.data() + cloth_slots.size();
    const auto h_cloth = ClassifyGpuSkinCustomHook(p40.data(), kClothVtbl, sane);
    assert(h_cloth.kind == GpuSkinCustomHookKind::XpbdCloth);
    assert(h_cloth.cloth_provider.count == 4u);
    assert(!h_cloth.cloth_provider.IsSubmeshCloth(0u));
    assert(h_cloth.cloth_provider.IsSubmeshCloth(1u));
    assert(!h_cloth.cloth_provider.IsSubmeshCloth(2u));
    assert(h_cloth.cloth_provider.IsSubmeshCloth(3u));

    alignas(16) std::array<u8, 0x40u> p498_deform{};
    *reinterpret_cast<u64*>(p498_deform.data()) = kDeformVtbl;
    const auto h_deform = ClassifyGpuSkinCustomHook(p498_deform.data(), kClothVtbl, sane);
    assert(h_deform.kind == GpuSkinCustomHookKind::OtherDeform);
    assert(h_deform.cloth_provider.count == 0u);

    std::printf(
        "[test_gpu_skinning] 2b. Per-submesh ClothXPBD & custom_hook (0x224df10) filter PASS\n");
}

static void TestMeshEntrySkinnedPredicateAndCollector(Vulkan::Instance& instance,
                                                      Vulkan::Scheduler& scheduler) {
    // 1. Pure predicate checks (`eboot.bin` `0x21d10b1`/`0x21d10de`, independent of `mat[0x1d]`).
    assert(!IsGpuSkinMeshEntrySkinned(nullptr));
    alignas(16) std::array<u8, 0x48u> me_probe{};
    assert(!IsGpuSkinMeshEntrySkinned(me_probe.data())); // rigid: me[0x04]==0 && palCnt==0
    me_probe[kGpuSkinMeshEntryHasInvBindOffset] = 1u;
    assert(IsGpuSkinMeshEntrySkinned(me_probe.data()));  // standard skinned: me[0x04]!=0
    me_probe[kGpuSkinMeshEntryHasInvBindOffset] = 0u;
    *reinterpret_cast<u16*>(me_probe.data() + kGpuSkinMeshEntryPaletteCountOffset) = 12u;
    assert(IsGpuSkinMeshEntrySkinned(me_probe.data()));  // palette skinned: palCnt!=0

    // 2. End-to-end `CollectGpuSkinningModelGlobal` test proving `me[0x04] != 0` and `palCnt != 0`
    //    are collected even when `resolvedMat[0x1d] == 0` (standard mobs/Hunter armor, `0x21d0809`),
    //    while rigid submeshes (`me[0x04] == 0 && palCnt == 0`) and null `skin_cache` are rejected!
    const char* prev_env = std::getenv("BB_GPU_SKINNING");
    const std::string saved_env = prev_env ? std::string{prev_env} : std::string{};
    const bool had_env = (prev_env != nullptr);
    setenv("BB_GPU_SKINNING", "2", 1);

    {
        VkGpuSkinningPass pass(instance, scheduler);
        assert(pass.IsEnabled() && pass.Mode() == GpuSkinningMode::Audit);
        assert(GpuSkinningEnabledGlobal() && GetGpuSkinningMode() == GpuSkinningMode::Audit);

        // Synthetic 1-stream skinned layout: Pos@0 (f6), Nrm@12 (f30), Tan@16 (f30), BI@24 (f30), BW@28 (f28)
        constexpr std::size_t kElemStride = 0x1cu;
        alignas(16) std::array<u8, 5u * kElemStride> elems{};
        auto set_elem = [&](u32 idx, u32 sem, u32 sidx, u32 fmt, u32 boff) {
            u8* e = elems.data() + static_cast<std::size_t>(idx) * kElemStride;
            *reinterpret_cast<u32*>(e + 0x00u) = sem;
            *reinterpret_cast<u32*>(e + 0x04u) = sidx;
            *reinterpret_cast<u32*>(e + 0x08u) = fmt;
            *reinterpret_cast<u32*>(e + 0x10u) = boff;
        };
        set_elem(0u, 0u, 0u, kFlverDxgiPosR32G32B32Float, 0u);
        set_elem(1u, 3u, 0u, kFlverDxgiUintU8x4, 12u);
        set_elem(2u, 6u, 0u, kFlverDxgiUintU8x4, 16u);
        set_elem(3u, 2u, 0u, kFlverDxgiUintU8x4, 24u);
        set_elem(4u, 1u, 0u, kFlverDxgiUnormU8x4, 28u);

        alignas(16) std::array<u8, 0x18u> layout_table{};
        *reinterpret_cast<const u8**>(layout_table.data() + 0x00u) = elems.data();
        *reinterpret_cast<u32*>(layout_table.data() + 0x08u) = 5u;

        // Synthetic GPU ref buffer (`vb0_gpu_obj`: base VA @+0x20, req size @+0x2c, mutable @+0x40=0)
        alignas(16) std::array<u8, 0x50u> vb_gpu_obj{};
        *reinterpret_cast<u64*>(vb_gpu_obj.data() + 0x20u) = 0x12340000ULL;
        *reinterpret_cast<u32*>(vb_gpu_obj.data() + 0x2cu) = 4096u;
        vb_gpu_obj[0x40u] = 0u;

        // Synthetic VB entry (stride 0x90): layoutIdx=0, stride=44, baseVtx=0, gpuObj, byteOff=0, vtxCnt=32
        alignas(16) std::array<u8, 0x90u> vb_table{};
        *reinterpret_cast<u32*>(vb_table.data() + 0x64u) = 0u;
        *reinterpret_cast<u32*>(vb_table.data() + 0x68u) = 44u;
        *reinterpret_cast<u32*>(vb_table.data() + 0x6cu) = 0u;
        *reinterpret_cast<const u8**>(vb_table.data() + 0x70u) = vb_gpu_obj.data();
        *reinterpret_cast<u32*>(vb_table.data() + 0x78u) = 0u;
        *reinterpret_cast<u32*>(vb_table.data() + 0x7cu) = 32u;

        std::array<s32, 2> vb_idx_arr{0, -1};

        // Resolved material with `mat[0x1d] == 0` (standard mob/Hunter armor, NOT dual-SRV cloth!)
        alignas(16) std::array<u8, 0x40u> mat_std{};
        *reinterpret_cast<u64*>(mat_std.data() + 0x08u) = ~0ULL; // dispMask lo
        *reinterpret_cast<u64*>(mat_std.data() + 0x10u) = ~0ULL; // dispMask hi
        mat_std[0x1du] = 0u; // Explicitly 0! Must STILL be collected via `me[0x04]` / `palCnt`!
        std::array<void*, 1> mat_table{mat_std.data()};

        // 3 submeshes on a 4-bone skinned character:
        //   submesh 0: `me[0x04] = 1`, `palCnt = 0`, `mat[0x1d] = 0` -> COLLECTED
        //   submesh 1: `me[0x04] = 0`, `palCnt = 0`, `mat[0x1d] = 0` -> REJECTED (rigid)
        //   submesh 2: `me[0x04] = 0`, `palCnt = 4`, `mat[0x1d] = 0` -> COLLECTED
        alignas(16) std::array<u8, 3u * 0x48u> mesh_table{};
        auto init_mesh = [&](u32 idx, u8 has_inv_bind, u16 pal_cnt) {
            u8* me = mesh_table.data() + static_cast<std::size_t>(idx) * 0x48u;
            *reinterpret_cast<u16*>(me + 0x00u) = 0u; // mat_idx
            *reinterpret_cast<u16*>(me + 0x02u) = static_cast<u16>(idx);
            me[0x04u] = has_inv_bind;
            *reinterpret_cast<u32*>(me + 0x10u) = 1u; // visible flag
            *reinterpret_cast<u16*>(me + 0x14u) = 1u; // LOD0
            *reinterpret_cast<u16*>(me + 0x18u) = pal_cnt;
            *reinterpret_cast<u16*>(me + 0x2au) = 1u; // num_vbs = 1
            *reinterpret_cast<const s32**>(me + 0x38u) = vb_idx_arr.data();
        };
        init_mesh(0u, 1u, 0u);
        init_mesh(1u, 0u, 0u);
        init_mesh(2u, 0u, 4u);

        alignas(16) std::array<u8, 0x300u> model_res{};
        *reinterpret_cast<s32*>(model_res.data() + 0x1cu) = 4; // bone_count
        *reinterpret_cast<s32*>(model_res.data() + 0xa0u) = 3; // mesh_count
        *reinterpret_cast<const u8**>(model_res.data() + 0xa8u) = mesh_table.data();
        *reinterpret_cast<const u8**>(model_res.data() + 0x170u) = vb_table.data();
        *reinterpret_cast<u32*>(model_res.data() + 0x190u) = 1u; // layout_count
        *reinterpret_cast<const u8**>(model_res.data() + 0x198u) = layout_table.data();
        model_res[0x200u] = 1u; // is_global_bone
        *reinterpret_cast<void***>(model_res.data() + 0x220u) = mat_table.data();
        *reinterpret_cast<void***>(model_res.data() + 0x228u) =
            mat_table.data() + mat_table.size();
        model_res[0x2ccu] = 1u; // gpu_ready

        std::array<GpuSkinBone3x4, 4> shadow_bones{};
        for (u32 b = 0u; b < 4u; ++b) {
            shadow_bones[b] = MakeRigidBone(0.0f, 0.0f, 0.0f, static_cast<float>(b), 0.0f, 0.0f);
        }
        alignas(16) std::array<u8, 0xc0u> skin_cache{};
        *reinterpret_cast<const float**>(skin_cache.data() + 0x20u) =
            reinterpret_cast<const float*>(shadow_bones.data());
        *reinterpret_cast<s32*>(skin_cache.data() + 0x98u) = 0; // cur_slot
        *reinterpret_cast<s32*>(skin_cache.data() + 0x9cu) = 2; // ring_cap
        *reinterpret_cast<const u8**>(skin_cache.data() + 0xb0u) = model_res.data();

        alignas(16) std::array<u8, 0x40u> dummy_entity{};
        *reinterpret_cast<u64*>(dummy_entity.data()) = 0x53a0070ULL; // SprjAsmModelDrawEntity vtbl

        // Case A: null `skin_cache` fast-rejects without collecting anything.
        CollectGpuSkinningModelGlobal(dummy_entity.data(), model_res.data(), nullptr, nullptr, 0ULL,
                                      ~0ULL, ~0ULL, 0x3eu, 0ULL);
        const u64 seq_null = SealGpuSkinningFrameGlobal();
        auto snap_null = FetchGpuSkinningSnapshotForTest(seq_null);
        assert(snap_null.has_value() && snap_null->unique_models == 0u && snap_null->tasks.empty());

        // Case B: valid `skin_cache` + `mat[0x1d] == 0` -> collects submeshes 0 & 2, skips rigid 1!
        CollectGpuSkinningModelGlobal(dummy_entity.data(), model_res.data(), skin_cache.data(),
                                      nullptr, 0ULL, ~0ULL, ~0ULL, 0x3eu, 0ULL);
        const u64 seq_ok = SealGpuSkinningFrameGlobal();
        auto snap_ok = FetchGpuSkinningSnapshotForTest(seq_ok);
        assert(snap_ok.has_value());
        assert(snap_ok->unique_models == 1u);
        assert(snap_ok->total_skinned_submeshes == 2u);
        assert(snap_ok->covered_submeshes == 2u);
        assert(snap_ok->tasks.size() == 2u);
        assert(snap_ok->tasks[0].key.mesh_idx == 0u);
        assert(snap_ok->tasks[1].key.mesh_idx == 2u);
        assert(snap_ok->single_stream_tasks == 2u && snap_ok->dual_stream_tasks == 0u);
        assert(snap_ok->bones.size() == 4u); // Deduplicated once across both submeshes!
        assert(snap_ok->fb_unsupported_vfmt == 0u && snap_ok->fb_no_bone_palette == 0u);
    }

    if (had_env) {
        setenv("BB_GPU_SKINNING", saved_env.c_str(), 1);
    } else {
        unsetenv("BB_GPU_SKINNING");
    }

    std::printf(
        "[test_gpu_skinning] 2c. me[0x04]/palCnt skinning predicate (mat[0x1d]==0) & collector "
        "PASS\n");
}

static void TestSpirvVal() {
    if (std::system("command -v spirv-val >/dev/null 2>&1") != 0) {
        std::printf("[test_gpu_skinning] 3. spirv-val not in PATH (skipped)\n");
        return;
    }
    const auto tmp = std::filesystem::temp_directory_path() / "bb_gpu_skinning_comp.spv";
    {
        std::ofstream ofs(tmp, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(GPU_SKINNING_COMP),
                  static_cast<std::streamsize>(sizeof(GPU_SKINNING_COMP)));
        assert(ofs.good());
    }
    const std::string cmd = "spirv-val --target-env vulkan1.3 \"" + tmp.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::filesystem::remove(tmp);
    assert(rc == 0);
    std::printf("[test_gpu_skinning] 3. spirv-val --target-env vulkan1.3 (GPU_SKINNING_COMP) PASS\n");
}

static void TestVulkanComputeSkinning() {
    Vulkan::Instance instance(0, false);
    if (!instance.IsGpuDrivenMdiSupported()) {
        std::printf("[test_gpu_skinning] 4. Vulkan BDA/MDI unsupported on test ICD (skipped)\n");
        return;
    }

    static vk::detail::DynamicLoader loader;
    vk::detail::DispatchLoaderDynamic d;
    d.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
    d.init(instance.GetInstance());
    d.init(instance.GetDevice());
    Vulkan::Scheduler scheduler(instance);
    TestMeshEntrySkinnedPredicateAndCollector(instance, scheduler);
    const vk::Device dev = instance.GetDevice();

    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    auto dsl = Check(dev.createDescriptorSetLayoutUnique(
        {
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        },
        nullptr, d));
    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(GpuSkinPushConstants),
    };
    const vk::DescriptorSetLayout dsl_h = *dsl;
    auto pipe_layout = Check(dev.createPipelineLayoutUnique(
        {
            .setLayoutCount = 1u,
            .pSetLayouts = &dsl_h,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pc_range,
        },
        nullptr, d));
    auto mod = Check(dev.createShaderModuleUnique(
        {
            .codeSize = sizeof(GPU_SKINNING_COMP),
            .pCode = GPU_SKINNING_COMP,
        },
        nullptr, d));
    auto pipeline = Check(dev.createComputePipelineUnique(
        {},
        vk::ComputePipelineCreateInfo{
            .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = *mod, .pName = "main"},
            .layout = *pipe_layout,
        },
        nullptr, d));

    // Build 340 varied rigid bones: [0..19] for Tasks 0/2, [20..339] (320 bones!) for Tasks 1/3.
    std::vector<GpuSkinBone3x4> bones(340u);
    for (u32 b = 0u; b < bones.size(); ++b) {
        const float fb = static_cast<float>(b);
        bones[b] = MakeRigidBone(0.17f * fb, -0.23f * fb, 0.11f * fb,
                                 std::sin(fb) * 4.5f, std::cos(fb * 0.5f) * 2.0f + 1.5f,
                                 fb * 0.05f - 8.0f);
    }

    // ---- Task 0: 1-stream 44 B, U8x4 bone indices (1-, 2-, 3-, and 4-bone vertices, +/- tan sign)
    constexpr u32 kT0Verts = 16u;
    constexpr u32 kT0Stride = 44u;
    std::vector<u8> vb_t0(kT0Verts * kT0Stride, 0u);
    for (u32 i = 0u; i < kT0Verts; ++i) {
        u8* dst = vb_t0.data() + i * kT0Stride;
        const float pos[3] = {0.25f * static_cast<float>(i) - 1.5f, 0.75f + 0.1f * static_cast<float>(i),
                              -0.4f * static_cast<float>(i & 3u)};
        std::memcpy(dst + 0u, pos, 12u);
        const float ang = 0.35f * static_cast<float>(i);
        const u32 nrm = PackU8x4(EncodeSignedU8(std::cos(ang)), EncodeSignedU8(std::sin(ang)),
                                 EncodeSignedU8(0.25f), 127u);
        const u32 tan = PackU8x4(EncodeSignedU8(-std::sin(ang)), EncodeSignedU8(std::cos(ang)),
                                 EncodeSignedU8(0.0f), (i & 1u) ? 0u : 254u);
        std::memcpy(dst + 12u, &nrm, 4u);
        std::memcpy(dst + 16u, &tan, 4u);
        const u32 bi = PackU8x4(static_cast<u8>(i % 20u), static_cast<u8>((i + 3u) % 20u),
                                static_cast<u8>((i + 7u) % 20u), static_cast<u8>((i + 11u) % 20u));
        u32 bw = 0u;
        if (i % 4u == 0u) {
            bw = PackU8x4(255u, 0u, 0u, 0u); // 1-bone
        } else if (i % 4u == 1u) {
            bw = PackU8x4(180u, 75u, 0u, 0u); // 2-bone
        } else if (i % 4u == 2u) {
            bw = PackU8x4(120u, 80u, 55u, 0u); // 3-bone
        } else {
            bw = PackU8x4(90u, 60u, 50u, 40u); // 4-bone (sum = 240 -> tests renormalization!)
        }
        std::memcpy(dst + 24u, &bi, 4u);
        std::memcpy(dst + 28u, &bw, 4u);
    }

    // ---- Task 1: 1-stream 48 B, U16x4 bone indices (320-bone boss skeleton indexing > 255!)
    constexpr u32 kT1Verts = 12u;
    constexpr u32 kT1Stride = 48u;
    std::vector<u8> vb_t1(kT1Verts * kT1Stride, 0u);
    for (u32 i = 0u; i < kT1Verts; ++i) {
        u8* dst = vb_t1.data() + i * kT1Stride;
        const float pos[3] = {-1.0f + 0.3f * static_cast<float>(i), 2.1f, 0.5f * static_cast<float>(i)};
        std::memcpy(dst + 0u, pos, 12u);
        const u32 nrm = PackU8x4(EncodeSignedU8(0.0f), EncodeSignedU8(0.6f), EncodeSignedU8(0.8f), 127u);
        const u32 tan = PackU8x4(EncodeSignedU8(1.0f), EncodeSignedU8(0.0f), EncodeSignedU8(0.0f), 254u);
        std::memcpy(dst + 12u, &nrm, 4u);
        std::memcpy(dst + 16u, &tan, 4u);
        const u16 bi[4] = {
            static_cast<u16>(260u + (i * 5u) % 60u), // > 255!
            static_cast<u16>(305u - (i * 3u) % 40u), // > 255!
            static_cast<u16>((i * 7u) % 100u),
            static_cast<u16>(319u),
        };
        std::memcpy(dst + 24u, bi, 8u);
        const u32 bw = PackU8x4(100u, 80u, 45u, 30u);
        std::memcpy(dst + 32u, &bw, 4u);
    }

    // ---- Task 2: 2-stream [20 B, 28 B], U8x4 bone indices (`chr/` split: Pos/Nrm/Tan S0, BI/BW S1)
    constexpr u32 kT2Verts = 20u;
    constexpr u32 kT2Stride0 = 20u;
    constexpr u32 kT2Stride1 = 28u;
    std::vector<u8> vb_t2_s0(kT2Verts * kT2Stride0, 0u);
    std::vector<u8> vb_t2_s1(kT2Verts * kT2Stride1, 0u);
    for (u32 i = 0u; i < kT2Verts; ++i) {
        u8* d0 = vb_t2_s0.data() + i * kT2Stride0;
        u8* d1 = vb_t2_s1.data() + i * kT2Stride1;
        const float pos[3] = {0.1f * static_cast<float>(i), -0.5f, 1.2f - 0.05f * static_cast<float>(i)};
        std::memcpy(d0 + 0u, pos, 12u);
        const u32 nrm = PackU8x4(EncodeSignedU8(0.3f), EncodeSignedU8(0.8f), EncodeSignedU8(-0.5f), 127u);
        const u32 tan = PackU8x4(EncodeSignedU8(0.9f), EncodeSignedU8(-0.3f), EncodeSignedU8(0.2f), 0u);
        std::memcpy(d0 + 12u, &nrm, 4u);
        std::memcpy(d0 + 16u, &tan, 4u);
        const u32 bi = PackU8x4(static_cast<u8>((i + 1u) % 20u), static_cast<u8>((i + 5u) % 20u), 0u, 0u);
        const u32 bw = PackU8x4(200u, 55u, 0u, 0u);
        std::memcpy(d1 + 8u, &bi, 4u);
        std::memcpy(d1 + 12u, &bw, 4u);
    }

    // ---- Task 3: 2-stream [12 B, 32 B], U16x4, NO tangent, plus deliberate OOB bone index clamp
    constexpr u32 kT3Verts = 8u;
    constexpr u32 kT3Stride0 = 12u;
    constexpr u32 kT3Stride1 = 32u;
    std::vector<u8> vb_t3_s0(kT3Verts * kT3Stride0, 0u);
    std::vector<u8> vb_t3_s1(kT3Verts * kT3Stride1, 0u);
    for (u32 i = 0u; i < kT3Verts; ++i) {
        u8* d0 = vb_t3_s0.data() + i * kT3Stride0;
        u8* d1 = vb_t3_s1.data() + i * kT3Stride1;
        const float pos[3] = {3.0f - 0.2f * static_cast<float>(i), 0.2f * static_cast<float>(i), -1.0f};
        std::memcpy(d0 + 0u, pos, 12u);
        const u32 nrm = PackU8x4(EncodeSignedU8(-0.7f), EncodeSignedU8(0.5f), EncodeSignedU8(0.5f), 127u);
        std::memcpy(d1 + 0u, &nrm, 4u);
        const u16 bi[4] = {
            (i == 7u) ? static_cast<u16>(999u) : static_cast<u16>(290u + i), // vtx 7 tests OOB clamp!
            static_cast<u16>(10u + i),
            0u,
            0u,
        };
        std::memcpy(d1 + 8u, bi, 8u);
        const u32 bw = PackU8x4(150u, 105u, 0u, 0u);
        std::memcpy(d1 + 16u, &bw, 4u);
    }

    // Upload all source VBs into Stream Vulkan buffers with real GPU BDAs.
    auto make_src_buf = [&](const std::vector<u8>& data, const char* name) {
        VideoCore::Buffer b(instance, 0, data.size(), VideoCore::MemoryType::Stream, name);
        std::memcpy(b.mapped_data.data(), data.data(), data.size());
        b.Flush(0u, data.size());
        assert(b.buffer.bda_addr != 0u);
        return b;
    };
    auto buf_t0 = make_src_buf(vb_t0, "TestSkinSrcT0");
    auto buf_t1 = make_src_buf(vb_t1, "TestSkinSrcT1");
    auto buf_t2_s0 = make_src_buf(vb_t2_s0, "TestSkinSrcT2S0");
    auto buf_t2_s1 = make_src_buf(vb_t2_s1, "TestSkinSrcT2S1");
    auto buf_t3_s0 = make_src_buf(vb_t3_s0, "TestSkinSrcT3S0");
    auto buf_t3_s1 = make_src_buf(vb_t3_s1, "TestSkinSrcT3S1");

    constexpr u32 kTotalVerts = kT0Verts + kT1Verts + kT2Verts + kT3Verts; // 56 verts
    constexpr u32 kCanaryVerts = 8u;
    constexpr u32 kDstAllocVerts = kTotalVerts + kCanaryVerts;

    std::vector<GpuSkinDispatchTask> tasks(4u);
    // Task 0
    tasks[0].src_vb0_bda = buf_t0.buffer.bda_addr;
    tasks[0].src_vb1_bda = 0u;
    tasks[0].first_global_vtx = 0u;
    tasks[0].vertex_count = kT0Verts;
    tasks[0].dst_curr_vtx_off = 0u;
    tasks[0].bone_base_idx = 0u;
    tasks[0].bone_count = 20u;
    tasks[0].strides_packed = PackGpuSkinStrides(kT0Stride, 0u);
    tasks[0].attr_pack0 = PackGpuSkinAttr0(0u, 12u, 16u, 24u);
    tasks[0].attr_pack1 = PackGpuSkinAttr1(28u, static_cast<u16>(kGpuSkinFlagHasTangent));
    tasks[0].slot_id = 1u;

    // Task 1 (U16x4, 320 bones starting at 20)
    tasks[1].src_vb0_bda = buf_t1.buffer.bda_addr;
    tasks[1].src_vb1_bda = 0u;
    tasks[1].first_global_vtx = kT0Verts;
    tasks[1].vertex_count = kT1Verts;
    tasks[1].dst_curr_vtx_off = kT0Verts;
    tasks[1].bone_base_idx = 20u;
    tasks[1].bone_count = 320u;
    tasks[1].strides_packed = PackGpuSkinStrides(kT1Stride, 0u);
    tasks[1].attr_pack0 = PackGpuSkinAttr0(0u, 12u, 16u, 24u);
    tasks[1].attr_pack1 =
        PackGpuSkinAttr1(32u, static_cast<u16>(kGpuSkinFlagHasTangent | kGpuSkinFlagBoneIdxU16));
    tasks[1].slot_id = 2u;

    // Task 2 (2-stream [20, 28], U8x4 in S1)
    tasks[2].src_vb0_bda = buf_t2_s0.buffer.bda_addr;
    tasks[2].src_vb1_bda = buf_t2_s1.buffer.bda_addr;
    tasks[2].first_global_vtx = kT0Verts + kT1Verts;
    tasks[2].vertex_count = kT2Verts;
    tasks[2].dst_curr_vtx_off = kT0Verts + kT1Verts;
    tasks[2].bone_base_idx = 0u;
    tasks[2].bone_count = 20u;
    tasks[2].strides_packed = PackGpuSkinStrides(kT2Stride0, kT2Stride1);
    tasks[2].attr_pack0 = PackGpuSkinAttr0(0u, 12u, 16u, 8u);
    tasks[2].attr_pack1 = PackGpuSkinAttr1(
        12u, static_cast<u16>(kGpuSkinFlagHasTangent | kGpuSkinFlagBoneIStream1 |
                              kGpuSkinFlagBoneWStream1));
    tasks[2].slot_id = 3u;

    // Task 3 (2-stream [12, 32], U16x4 in S1, Nrm in S1, NO tangent, OOB clamp on vtx 7)
    tasks[3].src_vb0_bda = buf_t3_s0.buffer.bda_addr;
    tasks[3].src_vb1_bda = buf_t3_s1.buffer.bda_addr;
    tasks[3].first_global_vtx = kT0Verts + kT1Verts + kT2Verts;
    tasks[3].vertex_count = kT3Verts;
    tasks[3].dst_curr_vtx_off = kT0Verts + kT1Verts + kT2Verts;
    tasks[3].bone_base_idx = 20u;
    tasks[3].bone_count = 320u;
    tasks[3].strides_packed = PackGpuSkinStrides(kT3Stride0, kT3Stride1);
    tasks[3].attr_pack0 = PackGpuSkinAttr0(0u, 0u, 0u, 8u);
    tasks[3].attr_pack1 = PackGpuSkinAttr1(
        16u, static_cast<u16>(kGpuSkinFlagBoneIdxU16 | kGpuSkinFlagNrmStream1 |
                              kGpuSkinFlagBoneIStream1 | kGpuSkinFlagBoneWStream1));
    tasks[3].slot_id = 4u;

    VideoCore::Buffer tasks_buf(instance, 0, tasks.size() * sizeof(GpuSkinDispatchTask),
                                VideoCore::MemoryType::Stream, "TestSkinTasks");
    std::memcpy(tasks_buf.mapped_data.data(), tasks.data(),
                tasks.size() * sizeof(GpuSkinDispatchTask));
    tasks_buf.Flush(0u, tasks.size() * sizeof(GpuSkinDispatchTask));

    VideoCore::Buffer bones_buf(instance, 0, bones.size() * sizeof(GpuSkinBone3x4),
                                VideoCore::MemoryType::Stream, "TestSkinBones");
    std::memcpy(bones_buf.mapped_data.data(), bones.data(), bones.size() * sizeof(GpuSkinBone3x4));
    bones_buf.Flush(0u, bones.size() * sizeof(GpuSkinBone3x4));

    const u64 dst_bytes = kDstAllocVerts * sizeof(GpuSkinnedVertex);
    VideoCore::Buffer dst_dev_buf(instance, 0, dst_bytes, VideoCore::MemoryType::DeviceLocal,
                                  "TestSkinDstDev");
    VideoCore::Buffer dst_rb_buf(instance, 0, dst_bytes, VideoCore::MemoryType::HostCached,
                                 "TestSkinDstRb");
    VideoCore::Buffer stats_dev_buf(instance, 0, sizeof(GpuSkinStatsGpu),
                                    VideoCore::MemoryType::DeviceLocal, "TestSkinStatsDev");
    VideoCore::Buffer stats_rb_buf(instance, 0, sizeof(GpuSkinStatsGpu),
                                   VideoCore::MemoryType::HostCached, "TestSkinStatsRb");

    GpuSkinPushConstants pc{};
    pc.task_count = static_cast<u32>(tasks.size());
    pc.total_vertices = kTotalVerts;
    pc.max_output_verts = kTotalVerts; // Strict cap: canary zone [kTotalVerts..kDstAllocVerts) must stay 0xCAFEBABE!
    pc.max_bones = static_cast<u32>(bones.size());
    pc.flags = 1u;

    const vk::Buffer th = tasks_buf.Handle();
    const vk::Buffer bh = bones_buf.Handle();
    const vk::Buffer ddh = dst_dev_buf.Handle();
    const vk::Buffer drh = dst_rb_buf.Handle();
    const vk::Buffer sdh = stats_dev_buf.Handle();
    const vk::Buffer srh = stats_rb_buf.Handle();
    const vk::Pipeline ph = *pipeline;
    const vk::PipelineLayout plh = *pipe_layout;
    const u32 groups_x = (kTotalVerts + kGpuSkinningWorkgroupSize - 1u) / kGpuSkinningWorkgroupSize;

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(ddh, 0u, dst_bytes, 0xCAFEBABEu, d);
        cmdbuf.fillBuffer(sdh, 0u, sizeof(GpuSkinStatsGpu), 0u, d);
        const vk::MemoryBarrier2 pre{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &pre}, d);

        const std::array<vk::DescriptorBufferInfo, 4> infos{{
            {th, 0u, VK_WHOLE_SIZE},
            {bh, 0u, VK_WHOLE_SIZE},
            {ddh, 0u, VK_WHOLE_SIZE},
            {sdh, 0u, sizeof(GpuSkinStatsGpu)},
        }};
        std::array<vk::WriteDescriptorSet, 4> writes{};
        for (u32 b = 0u; b < 4u; ++b) {
            writes[b] = {
                .dstBinding = b,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &infos[b],
            };
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ph, d);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, plh, 0u, writes, d);
        cmdbuf.pushConstants(plh, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc, d);
        cmdbuf.dispatch(groups_x, 1u, 1u, d);

        const vk::MemoryBarrier2 post_compute{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_compute}, d);

        const vk::BufferCopy dst_cp{0u, 0u, dst_bytes};
        cmdbuf.copyBuffer(ddh, drh, 1u, &dst_cp, d);
        const vk::BufferCopy st_cp{0u, 0u, sizeof(GpuSkinStatsGpu)};
        cmdbuf.copyBuffer(sdh, srh, 1u, &st_cp, d);

        const vk::MemoryBarrier2 post_copy{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_copy}, d);
    });
    scheduler.Finish();

    dst_rb_buf.Invalidate(0u, dst_bytes);
    stats_rb_buf.Invalidate(0u, sizeof(GpuSkinStatsGpu));

    GpuSkinStatsGpu st{};
    std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
    assert(st.tasks_dispatched == 4u);
    assert(st.verts_written == kTotalVerts);
    assert(st.oob_bone_clamps == 1u); // Exact single deliberate OOB bone index on Task 3 vtx 7!
    assert(st.zero_weight_verts == 0u);

    const auto* gpu_out = reinterpret_cast<const GpuSkinnedVertex*>(dst_rb_buf.mapped_data.data());

    const std::array<std::pair<const u8*, const u8*>, 4> src_ptrs{{
        {vb_t0.data(), nullptr},
        {vb_t1.data(), nullptr},
        {vb_t2_s0.data(), vb_t2_s1.data()},
        {vb_t3_s0.data(), vb_t3_s1.data()},
    }};

    float max_pos_err = 0.0f;
    float max_nrm_err = 0.0f;
    float max_tan_err = 0.0f;

    for (u32 ti = 0u; ti < 4u; ++ti) {
        const auto& t = tasks[ti];
        for (u32 v = 0u; v < t.vertex_count; ++v) {
            const GpuSkinnedVertex ref = SkinVertexReferenceCpu(
                src_ptrs[ti].first, src_ptrs[ti].second, v, t, bones.data(),
                static_cast<u32>(bones.size()));
            const GpuSkinnedVertex& got = gpu_out[t.dst_curr_vtx_off + v];

            float gp[3], gn[3], gt[4], rp[3], rn[3], rt[4];
            bool g_ht = false, r_ht = false;
            UnpackGpuSkinnedVertexCpu(got, gp, gn, gt, g_ht);
            UnpackGpuSkinnedVertexCpu(ref, rp, rn, rt, r_ht);

            const float pe = std::sqrt((gp[0] - rp[0]) * (gp[0] - rp[0]) +
                                       (gp[1] - rp[1]) * (gp[1] - rp[1]) +
                                       (gp[2] - rp[2]) * (gp[2] - rp[2]));
            const float ne = std::sqrt((gn[0] - rn[0]) * (gn[0] - rn[0]) +
                                       (gn[1] - rn[1]) * (gn[1] - rn[1]) +
                                       (gn[2] - rn[2]) * (gn[2] - rn[2]));
            max_pos_err = std::max(max_pos_err, pe);
            max_nrm_err = std::max(max_nrm_err, ne);
            assert(pe < 1e-5f);
            assert(ne < 5e-5f);
            assert(g_ht == r_ht);
            if (r_ht) {
                const float te = std::sqrt((gt[0] - rt[0]) * (gt[0] - rt[0]) +
                                           (gt[1] - rt[1]) * (gt[1] - rt[1]) +
                                           (gt[2] - rt[2]) * (gt[2] - rt[2]));
                max_tan_err = std::max(max_tan_err, te);
                assert(te < 5e-5f);
                assert(gt[3] == rt[3]);
            }
            assert(got.reserved == 0u);
        }
    }

    // Verify canary zone beyond `max_output_verts` has ZERO OOB writes.
    const auto* raw_u32 = reinterpret_cast<const u32*>(dst_rb_buf.mapped_data.data());
    const u32 canary_start = kTotalVerts * (sizeof(GpuSkinnedVertex) / sizeof(u32));
    const u32 canary_end = kDstAllocVerts * (sizeof(GpuSkinnedVertex) / sizeof(u32));
    for (u32 w = canary_start; w < canary_end; ++w) {
        assert(raw_u32[w] == 0xCAFEBABEu);
    }

    std::printf(
        "[test_gpu_skinning] 4. Live Vulkan compute skinning PASS "
        "(tasks=4 verts=%u oob_clamps=%u | max_pos_err=%.2e max_nrm_err=%.2e max_tan_err=%.2e | "
        "canary=0 OOB)\n",
        kTotalVerts, st.oob_bone_clamps, max_pos_err, max_nrm_err, max_tan_err);
}

int main() {
    TestEnvVramAndAbi();
    TestSlotAllocatorAndSeqRing();
    TestPerSubmeshXpbdClothFilter();
    TestSpirvVal();
    TestVulkanComputeSkinning();
    std::printf("[test_gpu_skinning] ALL TESTS PASSED!\n");
    return 0;
}

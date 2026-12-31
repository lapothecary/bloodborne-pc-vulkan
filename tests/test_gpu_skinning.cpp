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

#include "bbgpu/shaders/gbuf_cull_comp.h"
#include "bbgpu/shaders/gbuf_mdi_1l_frag.h"
#include "bbgpu/shaders/gbuf_mdi_2l_alb_frag.h"
#include "bbgpu/shaders/gbuf_mdi_2l_full_frag.h"
#include "bbgpu/shaders/gbuf_mdi_cutout_1l_frag.h"
#include "bbgpu/shaders/gbuf_mdi_depth_vert.h"
#include "bbgpu/shaders/gbuf_mdi_vert.h"
#include "bbgpu/shaders/gpu_skinning_comp.h"
#include "bbgpu/shaders/native_ao_prefilter_comp.h"
#include "bbgpu/shaders/skin_gbuf_mdi_cutout_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_cutout_mv_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_mv_vert.h"
#include "bbgpu/shaders/skin_gbuf_mdi_opaque_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_opaque_mv_frag.h"
#include "bbgpu/shaders/skin_gbuf_mdi_vert.h"
#include "bbgpu/shaders/skin_shadow_cutout_csm_frag.h"
#include "bbgpu/shaders/skin_shadow_cutout_mdi_vert.h"
#include "bbgpu/shaders/skin_shadow_cutout_pcss_frag.h"
#include "bbgpu/shaders/skin_shadow_cutout_vsm_frag.h"
#include "bbgpu/shaders/skin_shadow_mdi_vert.h"
#include "bbgpu/shaders/skin_vel_mdi_frag.h"
#include "bbgpu/shaders/skin_vel_mdi_vert.h"
#include "buffers/buffer.h"
#include "game_engine/game_engine_registry.h"
#include "platform/avplayer/movie_player_sync.h"
#include "render/bb_draw_bisect.h"
#include "render/gpu_skinning_types.h"
#include "render/sampler_lod_bias_policy.h"
#include "render/runtime.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_native_ao.h"
#include "render/scheduler.h"
#include "render/vk_gpu_skinning.h"
#include "render/vk_static_mesh_registry.h"
#include "shader/backend/spirv/native_shaders.h"
#include "shader/resource.h"
#include "shim/bbport_settings.h"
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
    // Step 3.2E: Default-ON (`Active`) on `beta` (explicit 0/off/false disables cleanly).
    assert(ParseGpuSkinningModeString(nullptr) == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("0") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("off") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("OFF") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("false") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("FALSE") == GpuSkinningMode::Off);
    assert(ParseGpuSkinningModeString("bogus") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("1") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("on") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("active") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("true") == GpuSkinningMode::Active);
    assert(ParseGpuSkinningModeString("2") == GpuSkinningMode::Audit);
    assert(ParseGpuSkinningModeString("audit") == GpuSkinningMode::Audit);
    assert(ParseGpuSkinningModeString("dryrun") == GpuSkinningMode::Audit);

    // Verbose 5s periodic log toggle (`BB_GPU_SKIN_LOG`): strictly default Off in production Active.
    assert(!ParseGpuSkinLogString(nullptr));
    assert(!ParseGpuSkinLogString(""));
    assert(!ParseGpuSkinLogString("0"));
    assert(!ParseGpuSkinLogString("off"));
    assert(ParseGpuSkinLogString("1"));
    assert(ParseGpuSkinLogString("on"));
    assert(ParseGpuSkinLogString("true"));

    // Compact (<= 6.5 GiB) vs Full VRAM profiles (1.5M full / 262k compact).
    const auto full = ComputeGpuSkinningPoolProfile(false);
    const auto compact = ComputeGpuSkinningPoolProfile(true);
    assert(!full.tight_vram && full.max_vertices == 1'572'864u && full.max_tasks == 4'096u &&
           full.max_bones == 32'768u);
    assert(compact.tight_vram && compact.max_vertices == 262'144u && compact.max_tasks == 1'024u &&
           compact.max_bones == 8'192u);
    assert(full.PingPongVramBytes() == 96ULL * 1024ULL * 1024ULL);
    assert(compact.PingPongVramBytes() == 16ULL * 1024ULL * 1024ULL);
    assert(compact.TotalBudgetBytes() < 20ULL * 1024ULL * 1024ULL);
    assert(full.TotalBudgetBytes() < 110ULL * 1024ULL * 1024ULL);
    assert(compact.TotalBudgetBytes() < full.TotalBudgetBytes());
    assert(Cpu1SafeVertexBudget(full.max_vertices) == 1'376'256u);
    assert(Cpu1SafeVertexBudget(compact.max_vertices) == 229'376u);

    // Live A/B predicate & exact FLVER2 LOD resolver checks.
    assert(!IsGpuSkinningShadowMdiSkipEffective(GpuSkinningMode::Off, false));
    assert(!IsGpuSkinningShadowMdiSkipEffective(GpuSkinningMode::Audit, false));
    assert(!IsGpuSkinningShadowMdiSkipEffective(GpuSkinningMode::Active, true));
    assert(IsGpuSkinningShadowMdiSkipEffective(GpuSkinningMode::Active, false));

    assert(ResolveFlverEffectiveLod(0u, 3u, 0x7u) == 0u);
    assert(ResolveFlverEffectiveLod(2u, 3u, 0x7u) == 2u);
    assert(ResolveFlverEffectiveLod(5u, 3u, 0x7u) == 2u);  // clamped to max_lod - 1
    assert(ResolveFlverEffectiveLod(2u, 3u, 0x3u) == 1u);  // bit 2 absent -> falls back to bit 1
    assert(ResolveFlverEffectiveLod(2u, 3u, 0x1u) == 0u);  // bits 2,1 absent -> falls back to 0

    // Step 3.2A-hotfix: LocalShadow cubemap face containing ONLY a CullBack torch draw
    // (`index_count == 3306` or `708`, `cull_none == 0`) MUST require BOTH `pipe_back` AND
    // `pipe_none` so the two-sided torch-handle overlay never binds `VK_NULL_HANDLE`.
    {
        struct FakeShadowDraw {
            u8 cull_none{0u};
            u32 index_count{0u};
        };
        assert(IsTorchHandleLocalShadowOverlay(true, 0u, 3306u));
        assert(IsTorchHandleLocalShadowOverlay(true, 0u, 708u));
        assert(!IsTorchHandleLocalShadowOverlay(false, 0u, 3306u)); // CSM has no torch overlay
        assert(!IsTorchHandleLocalShadowOverlay(true, 1u, 3306u));  // Already CullNone
        assert(!IsTorchHandleLocalShadowOverlay(true, 0u, 1200u));  // Regular mesh

        const std::array<FakeShadowDraw, 1> local_torch_3306{{{0u, 3306u}}};
        const auto req_3306 = ComputeGpuSkinShadowViewPipelineReqs(local_torch_3306, true);
        assert(req_3306.need_back && req_3306.need_none && req_3306.total_indices == 3306u);

        const std::array<FakeShadowDraw, 1> local_torch_708{{{0u, 708u}}};
        const auto req_708 = ComputeGpuSkinShadowViewPipelineReqs(local_torch_708, true);
        assert(req_708.need_back && req_708.need_none && req_708.total_indices == 708u);

        // Same draw in CSM (`is_local == false`): only `pipe_back` needed.
        const auto req_csm = ComputeGpuSkinShadowViewPipelineReqs(local_torch_3306, false);
        assert(req_csm.need_back && !req_csm.need_none && req_csm.total_indices == 3306u);

        // Regular CullBack draw on local face: only `pipe_back` needed.
        const std::array<FakeShadowDraw, 1> local_regular{{{0u, 1200u}}};
        const auto req_reg = ComputeGpuSkinShadowViewPipelineReqs(local_regular, true);
        assert(req_reg.need_back && !req_reg.need_none && req_reg.total_indices == 1200u);
    }

    // Sealed ABI checks (shared across G-Buffer, Shadows, Character MV, and v1.3.9 RT BLAS).
    static_assert(sizeof(GpuSkinnedVertex) == 32u);
    static_assert(alignof(GpuSkinnedVertex) == 16u);
    static_assert(offsetof(GpuSkinnedVertex, pos) == 0u);
    static_assert(sizeof(GpuSkinDispatchTask) == 64u);
    static_assert(alignof(GpuSkinDispatchTask) == 16u);
    static_assert(sizeof(GpuSkinBone3x4) == 48u);
    static_assert(sizeof(GpuSkinPushConstants) == 32u);
    static_assert(sizeof(GpuSkinStatsGpu) == 32u);
    static_assert(sizeof(GpuSkinShadowViewDesc) == 104u);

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

    // B3-1: Stationary bone-palette hash tracking across consecutive frames, pose changes & frame gaps.
    {
        GpuSkinSlotAllocator st_alloc(500u, /*retire_grace_frames=*/4u);
        const auto s1 = st_alloc.Acquire(enemy_a, 1u, 0xAAA1ULL);
        assert(s1.ok && !s1.prev_valid && s1.stationary_frames == 0u);
        const auto s2 = st_alloc.Acquire(enemy_a, 2u, 0xAAA1ULL);
        assert(s2.ok && s2.prev_valid && s2.stationary_frames == 1u);
        const auto s3 = st_alloc.Acquire(enemy_a, 3u, 0xAAA1ULL);
        assert(s3.ok && s3.prev_valid && s3.stationary_frames == 2u);
        // Pose moved -> resets to 0!
        const auto s4 = st_alloc.Acquire(enemy_a, 4u, 0xBBB2ULL);
        assert(s4.ok && s4.prev_valid && s4.stationary_frames == 0u);
        // Same new pose on next frame -> stationary again (1).
        const auto s5 = st_alloc.Acquire(enemy_a, 5u, 0xBBB2ULL);
        assert(s5.ok && s5.prev_valid && s5.stationary_frames == 1u);
        // Frame gap (skipped frame 6) -> resets to 0 even with identical hash!
        const auto s7 = st_alloc.Acquire(enemy_a, 7u, 0xBBB2ULL);
        assert(s7.ok && !s7.prev_valid && s7.stationary_frames == 0u);
    }

    // On-demand stale eviction (Step 3.2A): when pool is full of unseen grace-period slots,
    // acquiring a new slot on frame 20 evicts stale frame-11 `boss` without touching live slots!
    {
        GpuSkinSlotAllocator evict_alloc(1000u, /*retire_grace_frames=*/8u);
        assert(evict_alloc.Acquire(enemy_a, 1u).ok); // [0..300)
        assert(evict_alloc.Acquire(enemy_b, 1u).ok); // [300..600)
        assert(evict_alloc.Acquire(weapon, 1u).ok);  // [600..1000)
        // Touch enemy_a on frame 2 so ONLY enemy_b + weapon are stale (`last_frame < 2`).
        assert(evict_alloc.Acquire(enemy_a, 2u).ok);
        const GpuSkinEntityKey giant{0x50000000ULL, 0x60000000ULL, 0u, 650u};
        const auto giant_acq = evict_alloc.Acquire(giant, 2u);
        assert(giant_acq.ok && !giant_acq.prev_valid && giant_acq.vtx_offset == 300u);
        assert(evict_alloc.ActiveSlotCount() == 2u); // enemy_a + giant
        // Pool has only 50 free verts left & both active slots are live on frame 2 -> must fail cleanly.
        const GpuSkinEntityKey too_big{0x70000000ULL, 0x80000000ULL, 0u, 100u};
        assert(!evict_alloc.Acquire(too_big, 2u).ok);
        assert(evict_alloc.ActiveSlotCount() == 2u);
    }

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
    const u64 s4 = ring.PublishWithSeq(77u, DummySnap{0u, 404u});
    assert(s4 == 77u);
    // Fetch s2 out-of-order, then s1, then s3, then s4; duplicate fetch returns nullopt.
    auto f2 = ring.FetchBySeq(s2);
    assert(f2.has_value() && f2->payload == 202u && f2->seq == s2);
    assert(!ring.FetchBySeq(s2).has_value());
    auto f1 = ring.FetchBySeq(s1);
    auto f3 = ring.FetchBySeq(s3);
    auto f4 = ring.FetchBySeq(77u);
    assert(f1.has_value() && f1->payload == 101u);
    assert(f3.has_value() && f3->payload == 303u);
    assert(f4.has_value() && f4->payload == 404u && f4->seq == 77u);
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
                                                      Vulkan::Scheduler& scheduler,
                                                      Vulkan::Runtime& runtime) {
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
        VkGpuSkinningPass pass(instance, scheduler, runtime);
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
        const auto r_null = CollectGpuSkinningModelGlobal(
            dummy_entity.data(), model_res.data(), nullptr, nullptr, 0ULL, ~0ULL, ~0ULL, 0x3eu,
            0ULL);
        assert(!r_null.skip_entire_shadow_emit && r_null.clear_vis_lo == 0ULL &&
               r_null.clear_vis_hi == 0ULL);
        const u64 seq_null = SealGpuSkinningFrameGlobal();
        auto snap_null = FetchGpuSkinningSnapshotForTest(seq_null);
        assert(snap_null.has_value() && snap_null->unique_models == 0u && snap_null->tasks.empty());

        // Case B: valid `skin_cache` + `mat[0x1d] == 0` -> collects submeshes 0 & 2, skips rigid 1!
        const auto r_audit = CollectGpuSkinningModelGlobal(
            dummy_entity.data(), model_res.data(), skin_cache.data(), nullptr, 0ULL, ~0ULL, ~0ULL,
            0x3eu, 0ULL);
        assert(!r_audit.skip_entire_shadow_emit && r_audit.clear_vis_lo == 0ULL &&
               r_audit.clear_vis_hi == 0ULL);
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

    // 3. Step 3.2A: Skinned Shadow MDI collection, pure/mixed legacy skip, CPU-1 budget overflow
    //    no-skip invariant, and live `Force Legacy (A/B)` toggle test!
    setenv("BB_GPU_SKINNING", "1", 1);
    BbSettings::Get().dbg_gpu_skinning_force_legacy.store(false, std::memory_order_relaxed);
    {
        VkGpuSkinningPass pass(instance, scheduler, runtime);
        assert(pass.IsEnabled() && pass.Mode() == GpuSkinningMode::Active);
        assert(IsGpuSkinningShadowMdiActiveGlobal());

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

        // Two VBs: vb0 = 32 verts (fits), vb1 = 1,200,000 verts (exceeds CPU-1 safe budget!).
        alignas(16) std::array<u8, 0x50u> vb_small_gpu{};
        *reinterpret_cast<u64*>(vb_small_gpu.data() + 0x20u) = 0x12340000ULL;
        *reinterpret_cast<u32*>(vb_small_gpu.data() + 0x2cu) = 4096u;
        alignas(16) std::array<u8, 0x50u> vb_huge_gpu{};
        *reinterpret_cast<u64*>(vb_huge_gpu.data() + 0x20u) = 0x22340000ULL;
        *reinterpret_cast<u32*>(vb_huge_gpu.data() + 0x2cu) = 1'600'000u * 44u;

        alignas(16) std::array<u8, 2u * 0x90u> vb_table{};
        auto init_vb = [&](u32 idx, const u8* gpu_obj, u32 vcnt) {
            u8* vb = vb_table.data() + static_cast<std::size_t>(idx) * 0x90u;
            *reinterpret_cast<u32*>(vb + 0x64u) = 0u;
            *reinterpret_cast<u32*>(vb + 0x68u) = 44u;
            *reinterpret_cast<u32*>(vb + 0x6cu) = 0u;
            *reinterpret_cast<const u8**>(vb + 0x70u) = gpu_obj;
            *reinterpret_cast<u32*>(vb + 0x78u) = 0u;
            *reinterpret_cast<u32*>(vb + 0x7cu) = vcnt;
        };
        init_vb(0u, vb_small_gpu.data(), 32u);
        init_vb(1u, vb_huge_gpu.data(), 1'600'000u);

        // Synthetic IB table (stride 0x20): TriangleList (4), u16 (0x39), CullBack (2), 36 indices
        alignas(16) std::array<u8, 0x50u> ib_gpu_obj{};
        *reinterpret_cast<u64*>(ib_gpu_obj.data() + 0x20u) = 0x33340000ULL;
        *reinterpret_cast<u32*>(ib_gpu_obj.data() + 0x2cu) = 4096u;
        alignas(16) std::array<u8, 0x40u> ib_wrap{};
        *reinterpret_cast<u32*>(ib_wrap.data() + 0x08u) = 0u;
        *reinterpret_cast<const u8**>(ib_wrap.data() + 0x10u) = ib_gpu_obj.data();
        alignas(16) std::array<u8, 0x20u> ib_table{};
        *reinterpret_cast<s32*>(ib_table.data() + 0x00u) = 0;      // LOD 0, non-negative
        *reinterpret_cast<u32*>(ib_table.data() + 0x04u) = 4u;     // TriangleList
        *reinterpret_cast<u32*>(ib_table.data() + 0x08u) = 0x39u;  // u16
        *reinterpret_cast<u32*>(ib_table.data() + 0x0cu) = 2u;     // CullBack
        *reinterpret_cast<u32*>(ib_table.data() + 0x10u) = 36u;    // index_count
        *reinterpret_cast<u32*>(ib_table.data() + 0x14u) = 0u;     // sub_start
        *reinterpret_cast<const u8**>(ib_table.data() + 0x18u) = ib_wrap.data();

        // Materials: mat0 = opaque (matFlags=1, info8c=0), mat1 = alpha cutout (matFlags=1, info8c=1)
        alignas(16) std::array<u8, 0xa0u> flver_opaque{};
        alignas(16) std::array<u8, 0xa0u> flver_cutout{};
        *reinterpret_cast<u32*>(flver_cutout.data() + 0x8cu) = 1u;

        alignas(16) std::array<u8, 0x98u> mat_opaque{};
        *reinterpret_cast<u64*>(mat_opaque.data() + 0x08u) = ~0ULL;
        *reinterpret_cast<u64*>(mat_opaque.data() + 0x10u) = ~0ULL;
        *reinterpret_cast<u32*>(mat_opaque.data() + 0x18u) = 1u;
        *reinterpret_cast<const u8**>(mat_opaque.data() + 0x88u) = flver_opaque.data();

        alignas(16) std::array<u8, 0x98u> mat_cutout{};
        *reinterpret_cast<u64*>(mat_cutout.data() + 0x08u) = ~0ULL;
        *reinterpret_cast<u64*>(mat_cutout.data() + 0x10u) = ~0ULL;
        *reinterpret_cast<u32*>(mat_cutout.data() + 0x18u) = 1u;
        *reinterpret_cast<const u8**>(mat_cutout.data() + 0x88u) = flver_cutout.data();
        std::array<void*, 2> mat_table{mat_opaque.data(), mat_cutout.data()};

        std::array<s32, 1> vb_idx_small{0};
        std::array<s32, 1> vb_idx_huge{1};
        std::array<s32, 1> ib_idx_arr{0};

        alignas(16) std::array<u8, 2u * 0x48u> mesh_pure{};
        alignas(16) std::array<u8, 2u * 0x48u> mesh_mixed{};
        alignas(16) std::array<u8, 0x48u> mesh_huge{};
        auto init_sh_mesh = [&](u8* dst, u16 mat_i, u16 sub_i, const s32* vb_arr) {
            *reinterpret_cast<u16*>(dst + 0x00u) = mat_i;
            *reinterpret_cast<u16*>(dst + 0x02u) = sub_i;
            dst[0x04u] = 1u; // has_inv_bind
            *reinterpret_cast<u32*>(dst + 0x10u) = 1u;
            *reinterpret_cast<u16*>(dst + 0x14u) = 1u; // LOD0
            *reinterpret_cast<u16*>(dst + 0x28u) = 1u; // num_ibs = 1
            *reinterpret_cast<u16*>(dst + 0x2au) = 1u; // num_vbs = 1
            *reinterpret_cast<const s32**>(dst + 0x30u) = ib_idx_arr.data();
            *reinterpret_cast<const s32**>(dst + 0x38u) = vb_arr;
        };
        init_sh_mesh(mesh_pure.data() + 0u * 0x48u, 0u, 0u, vb_idx_small.data());
        init_sh_mesh(mesh_pure.data() + 1u * 0x48u, 0u, 1u, vb_idx_small.data());
        init_sh_mesh(mesh_mixed.data() + 0u * 0x48u, 0u, 0u, vb_idx_small.data());
        init_sh_mesh(mesh_mixed.data() + 1u * 0x48u, 1u, 1u, vb_idx_small.data());
        init_sh_mesh(mesh_huge.data(), 0u, 0u, vb_idx_huge.data());

        auto make_model = [&](u8* mr, u32 mcnt, const u8* mtbl) {
            *reinterpret_cast<s32*>(mr + 0x1cu) = 4;
            *reinterpret_cast<s32*>(mr + 0xa0u) = static_cast<s32>(mcnt);
            *reinterpret_cast<const u8**>(mr + 0xa8u) = mtbl;
            *reinterpret_cast<u32*>(mr + 0xb4u) = 1u; // lod_bitmask (LOD0)
            *reinterpret_cast<const u8**>(mr + 0x138u) = ib_table.data();
            *reinterpret_cast<const u8**>(mr + 0x170u) = vb_table.data();
            *reinterpret_cast<u32*>(mr + 0x190u) = 1u;
            *reinterpret_cast<const u8**>(mr + 0x198u) = layout_table.data();
            mr[0x200u] = 1u;
            *reinterpret_cast<u32*>(mr + 0x204u) = 1u; // max_lod
            *reinterpret_cast<void***>(mr + 0x220u) = mat_table.data();
            *reinterpret_cast<void***>(mr + 0x228u) = mat_table.data() + mat_table.size();
            mr[0x2ccu] = 1u;
        };
        alignas(16) std::array<u8, 0x300u> mr_pure{}, mr_mixed{}, mr_huge{};
        make_model(mr_pure.data(), 2u, mesh_pure.data());
        make_model(mr_mixed.data(), 2u, mesh_mixed.data());
        make_model(mr_huge.data(), 1u, mesh_huge.data());

        std::array<GpuSkinBone3x4, 4> bones{};
        alignas(16) std::array<u8, 0xc0u> sc_pure{}, sc_mixed{}, sc_huge{};
        auto init_sc = [&](u8* sc, const u8* mr) {
            *reinterpret_cast<const float**>(sc + 0x20u) =
                reinterpret_cast<const float*>(bones.data());
            *reinterpret_cast<s32*>(sc + 0x98u) = 0;
            *reinterpret_cast<s32*>(sc + 0x9cu) = 2;
            *reinterpret_cast<const u8**>(sc + 0xb0u) = mr;
        };
        init_sc(sc_pure.data(), mr_pure.data());
        init_sc(sc_mixed.data(), mr_mixed.data());
        init_sc(sc_huge.data(), mr_huge.data());

        alignas(16) std::array<u8, 0x40u> ent_pure{}, ent_mixed{}, ent_huge{};

        GpuSkinShadowViewDesc sv{};
        sv.viewport_dim = 2048u;
        sv.pass_id = 3u;
        sv.cascade_idx = 2u;
        sv.kind = static_cast<u32>(GpuSkinShadowViewKind::CsmDynAtlas);
        u64 armed_seq = 0u;
        u32 armed_vidx = 0u;
        assert(BeginGpuSkinShadowViewGlobal(sv, armed_seq, armed_vidx) && armed_seq != 0u &&
               armed_vidx == 0u);

        // Pure opaque skinned model: 100% covered -> skip entire legacy shadow emit!
        const auto r_pure = CollectGpuSkinningModelGlobal(
            ent_pure.data(), mr_pure.data(), sc_pure.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 3u,
            0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
        assert(r_pure.skip_entire_shadow_emit);

        // Mixed model (submesh 0 opaque + submesh 1 cutout): ONLY bit 0 cleared; cutout stays legacy!
        const auto r_mixed = CollectGpuSkinningModelGlobal(
            ent_mixed.data(), mr_mixed.data(), sc_mixed.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 3u,
            0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
        assert(!r_mixed.skip_entire_shadow_emit);
        assert(r_mixed.clear_vis_lo == 1ULL && r_mixed.clear_vis_hi == 0ULL);

        // Over-budget model (1.6M verts > safe CPU-1 budget): NEVER admitted, NEVER skipped!
        const auto r_huge = CollectGpuSkinningModelGlobal(
            ent_huge.data(), mr_huge.data(), sc_huge.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 3u,
            0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
        assert(!r_huge.skip_entire_shadow_emit);
        assert(r_huge.clear_vis_lo == 0ULL && r_huge.clear_vis_hi == 0ULL);

        const u32 recorded_draws = EndGpuSkinShadowViewGlobal(3u, armed_vidx);
        assert(recorded_draws == 3u); // 2 from pure + 1 opaque from mixed + 0 from over-budget!

        const u64 sealed_seq = SealGpuSkinningFrameGlobal();
        assert(sealed_seq == armed_seq);
        auto snap_sh = FetchGpuSkinningSnapshotForTest(sealed_seq);
        assert(snap_sh.has_value());
        assert(snap_sh->shadow_views.size() == 1u);
        assert(snap_sh->shadow_draws.size() == 3u);
        assert(snap_sh->shadow_draws_recorded == 3u);
        assert(snap_sh->shadow_draws_recorded >= snap_sh->shadow_submeshes_skipped_total);
        assert(snap_sh->fb_over_budget == 1u);
        assert(snap_sh->shadow_models_skipped_full == 1u);
        assert(snap_sh->shadow_submeshes_skipped_total == 3u);
        assert(snap_sh->shadow_rej.cut_nobindless == 1u); // info8c==1 cutout submesh (bindless=nullptr)
        assert(snap_sh->shadow_rej.alpha == 0u);
        assert(snap_sh->shadow_rej.matflg == 0u);
        assert(snap_sh->shadow_rej.notask == 1u); // over-budget mr_huge had 0 admitted tasks
        assert(snap_sh->shadow_rej.unarmed == 0u);

        // Step 3.2A-fix #1: Handle-only guest IB resolution (NO BDA required!).
        {
            const auto ib_direct = SelectGpuSkinIndexBuffer(0x1111ULL, 0x40u, 1024u, 512u, 0x2222ULL, 0u);
            assert(ib_direct.handle == 0x1111ULL && ib_direct.offset == 0x40u);
            // Clamped DirectBuffers span too short -> fallback to BufferCache handle without BDA!
            const auto ib_fb = SelectGpuSkinIndexBuffer(0x1111ULL, 0x40u, 256u, 512u, 0x2222ULL, 0x80u);
            assert(ib_fb.handle == 0x2222ULL && ib_fb.offset == 0x80u);
            // DirectBuffers miss -> BufferCache handle succeeds with zero BDA.
            const auto ib_cache = SelectGpuSkinIndexBuffer(0ULL, 0u, 0u, 512u, 0x3333ULL, 0x10u);
            assert(ib_cache.handle == 0x3333ULL && ib_cache.offset == 0x10u);
            const auto ib_none = SelectGpuSkinIndexBuffer(0ULL, 0u, 0u, 512u, 0ULL, 0u);
            assert(ib_none.handle == 0ULL);
        }

        // Step 3.2A-fix #2: Unexecuted-view audit (`sh_drop_unexec_views` / `sh_drop_unexec_draws`).
        {
            struct FakeResolvedView {
                std::vector<u32> draws;
                bool executed{false};
            };
            std::vector<FakeResolvedView> views_with_drops{
                {{1u, 2u, 3u, 4u, 5u}, true}, // Executed -> ok
                {{}, false},                  // Empty unexecuted -> benign (e.g. empty CSM cascade)
                {{1u, 2u, 3u, 4u, 5u, 6u, 7u}, false}, // Unexecuted non-empty -> 1 view, 7 draws
                {{1u, 2u, 3u}, false},                 // Unexecuted non-empty -> +1 view, +3 draws
            };
            const auto aud_bad = AuditGpuSkinUnexecutedViews(views_with_drops);
            assert(aud_bad.views == 2u && aud_bad.draws == 10u);
            views_with_drops[2].executed = true;
            views_with_drops[3].executed = true;
            const auto aud_ok = AuditGpuSkinUnexecutedViews(views_with_drops);
            assert(aud_ok.views == 0u && aud_ok.draws == 0u);
        }

        // Step 3.2A-fix #3: Opaque mat_flags predicate (`0x01` + `0x80` 'Emi' with `info8c == 0`).
        {
            assert(IsGpuSkinShadowOpaqueMaterial(0x01u, 0u));
            assert(IsGpuSkinShadowOpaqueMaterial(0x80u, 0u));
            assert(!IsGpuSkinShadowOpaqueMaterial(0x80u, 1u));
            assert(!IsGpuSkinShadowOpaqueMaterial(0x04u, 0u));
            assert(!IsGpuSkinShadowOpaqueMaterial(0x02u, 0u));
        }

        // Step 3.2A-fix #4: ParScenePass deferred-seal synchronization invariant!
        // Simulates `sub_2297000` (Main Scene) calling `SealOrReserveGpuSkinningFrameGlobal()`
        // BEFORE parallel CSM worker `sub_229cb70` finishes `Q2`/`Q3`: all cascades MUST share
        // the exact same `snap_seq`, stay armed until `LeaveScenePassExecuteAndSealIfPendingGlobal()`,
        // and preserve `draws_recorded >= skip_cpu1` with `unarmed == 0`!
        {
            EnterScenePassExecuteGlobal();
            GpuSkinShadowViewDesc sv_q0 = sv;
            sv_q0.pass_id = 1u;
            sv_q0.cascade_idx = 0u;
            sv_q0.kind = static_cast<u32>(GpuSkinShadowViewKind::CsmLive);
            u64 seq_q0 = 0u;
            u32 vidx_q0 = 0u;
            assert(BeginGpuSkinShadowViewGlobal(sv_q0, seq_q0, vidx_q0) && seq_q0 != 0u);
            const auto r_q0 = CollectGpuSkinningModelGlobal(
                ent_pure.data(), mr_pure.data(), sc_pure.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 1u,
                0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
            assert(r_q0.skip_entire_shadow_emit);

            // Main Scene `sub_2297000` finishes early and reserves seq (MUST NOT clear armed passes!).
            const u64 reserved_seq = SealOrReserveGpuSkinningFrameGlobal();
            assert(reserved_seq == seq_q0);
            // Not published yet until ParFor joins!
            assert(!FetchGpuSkinningSnapshotForTest(reserved_seq).has_value());

            // Parallel CSM worker now arms & traverses `Q3` (`pass_id = 4`) AFTER Main Scene reserved!
            GpuSkinShadowViewDesc sv_q3 = sv;
            sv_q3.pass_id = 4u;
            sv_q3.cascade_idx = 3u;
            sv_q3.kind = static_cast<u32>(GpuSkinShadowViewKind::CsmDynAtlas);
            u64 seq_q3 = 0u;
            u32 vidx_q3 = 0u;
            assert(BeginGpuSkinShadowViewGlobal(sv_q3, seq_q3, vidx_q3));
            assert(seq_q3 == seq_q0); // Exact same frame seq!
            const auto r_q3 = CollectGpuSkinningModelGlobal(
                ent_pure.data(), mr_pure.data(), sc_pure.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 4u,
                0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
            assert(r_q3.skip_entire_shadow_emit);

            // ParFor joins -> `GameEngine_ScenePass_Execute` seals once for the entire frame!
            const u64 final_seq = LeaveScenePassExecuteAndSealIfPendingGlobal();
            assert(final_seq == seq_q0);
            auto snap_par = FetchGpuSkinningSnapshotForTest(final_seq);
            assert(snap_par.has_value());
            assert(snap_par->shadow_views.size() == 2u);
            assert(snap_par->shadow_draws.size() == 4u);
            assert(snap_par->shadow_draws_recorded == 4u);
            assert(snap_par->shadow_submeshes_skipped_total == 4u);
            assert(snap_par->shadow_rej.unarmed == 0u);
        }

        // Phase 1 (144-face extended local shadows): verify extended pass slots `64..159`
        // (`viewIdx = 8`, `passId = 5` -> slot 64; `viewIdx = 9`, `passId = 0x34` -> slot 159)
        // arm, record skinned shadow draws, and unarm cleanly without colliding with slots `0..63`.
        {
            GpuSkinShadowViewDesc sv_ext8 = sv;
            sv_ext8.pass_id = 64u;
            sv_ext8.cascade_idx = 0u;
            sv_ext8.kind = static_cast<u32>(GpuSkinShadowViewKind::LocalShadow);
            u64 seq_e8 = 0u;
            u32 vidx_e8 = 0u;
            assert(BeginGpuSkinShadowViewGlobal(sv_ext8, seq_e8, vidx_e8) && seq_e8 != 0u);
            const auto r_e8 = CollectGpuSkinningModelGlobal(
                ent_pure.data(), mr_pure.data(), sc_pure.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 64u,
                0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
            assert(r_e8.skip_entire_shadow_emit);
            assert(EndGpuSkinShadowViewGlobal(64u, vidx_e8) == 2u);

            GpuSkinShadowViewDesc sv_ext9 = sv;
            sv_ext9.pass_id = 159u;
            sv_ext9.cascade_idx = 0u;
            sv_ext9.kind = static_cast<u32>(GpuSkinShadowViewKind::LocalShadow);
            u64 seq_e9 = 0u;
            u32 vidx_e9 = 0u;
            assert(BeginGpuSkinShadowViewGlobal(sv_ext9, seq_e9, vidx_e9) && seq_e9 == seq_e8);
            const auto r_e9 = CollectGpuSkinningModelGlobal(
                ent_pure.data(), mr_pure.data(), sc_pure.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 159u,
                0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
            assert(r_e9.skip_entire_shadow_emit);
            assert(EndGpuSkinShadowViewGlobal(159u, vidx_e9) == 2u);

            // Out-of-range slot 160 must be rejected cleanly.
            GpuSkinShadowViewDesc sv_oob = sv;
            sv_oob.pass_id = 160u;
            u64 seq_oob = 0u;
            u32 vidx_oob = 0u;
            assert(!BeginGpuSkinShadowViewGlobal(sv_oob, seq_oob, vidx_oob));

            auto snap_ext = FetchGpuSkinningSnapshotForTest(SealGpuSkinningFrameGlobal());
            assert(snap_ext.has_value());
            assert(snap_ext->shadow_views.size() == 2u);
            assert(snap_ext->shadow_draws.size() == 4u);
        }

        // Live Force Legacy toggle: immediately disables view arming & legacy skipping!
        BbSettings::Get().dbg_gpu_skinning_force_legacy.store(true, std::memory_order_relaxed);
        assert(!IsGpuSkinningShadowMdiActiveGlobal());
        u64 fl_seq = 0u;
        u32 fl_vidx = 0u;
        assert(!BeginGpuSkinShadowViewGlobal(sv, fl_seq, fl_vidx));
        const auto r_fl = CollectGpuSkinningModelGlobal(
            ent_pure.data(), mr_pure.data(), sc_pure.data(), nullptr, 0ULL, ~0ULL, ~0ULL, 3u,
            0ULL, 0u, 0x87u, ~0ULL, ~0ULL, true);
        assert(!r_fl.skip_entire_shadow_emit && r_fl.clear_vis_lo == 0ULL);
        (void)FetchGpuSkinningSnapshotForTest(SealGpuSkinningFrameGlobal());
        BbSettings::Get().dbg_gpu_skinning_force_legacy.store(false, std::memory_order_relaxed);
    }

    if (had_env) {
        setenv("BB_GPU_SKINNING", saved_env.c_str(), 1);
    } else {
        unsetenv("BB_GPU_SKINNING");
    }

    std::printf(
        "[test_gpu_skinning] 2c. me[0x04]/palCnt collector + Step 3.2A Skinned Shadow MDI / "
        "budget-overflow / live Force-Legacy invariants PASS\n");
}

static void TestSpirvVal() {
    if (std::system("command -v spirv-val >/dev/null 2>&1") != 0) {
        std::printf("[test_gpu_skinning] 3. spirv-val not in PATH (skipped)\n");
        return;
    }
    auto check_spv = [](const char* filename, const u32* words, std::size_t bytes) {
        const auto tmp = std::filesystem::temp_directory_path() / filename;
        {
            std::ofstream ofs(tmp, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(words), static_cast<std::streamsize>(bytes));
            assert(ofs.good());
        }
        const std::string cmd = "spirv-val --target-env vulkan1.3 \"" + tmp.string() + "\"";
        const int rc = std::system(cmd.c_str());
        std::filesystem::remove(tmp);
        assert(rc == 0);
    };
    check_spv("bb_gpu_skinning_comp.spv", GPU_SKINNING_COMP, sizeof(GPU_SKINNING_COMP));
    check_spv("bb_skin_shadow_mdi_vert.spv", SKIN_SHADOW_MDI_VERT, sizeof(SKIN_SHADOW_MDI_VERT));
    check_spv("bb_skin_shadow_cutout_mdi_vert.spv", SKIN_SHADOW_CUTOUT_MDI_VERT,
              sizeof(SKIN_SHADOW_CUTOUT_MDI_VERT));
    check_spv("bb_skin_shadow_cutout_csm_frag.spv", SKIN_SHADOW_CUTOUT_CSM_FRAG,
              sizeof(SKIN_SHADOW_CUTOUT_CSM_FRAG));
    check_spv("bb_skin_shadow_cutout_pcss_frag.spv", SKIN_SHADOW_CUTOUT_PCSS_FRAG,
              sizeof(SKIN_SHADOW_CUTOUT_PCSS_FRAG));
    check_spv("bb_skin_shadow_cutout_vsm_frag.spv", SKIN_SHADOW_CUTOUT_VSM_FRAG,
              sizeof(SKIN_SHADOW_CUTOUT_VSM_FRAG));
    check_spv("bb_skin_gbuf_mdi_vert.spv", SKIN_GBUF_MDI_VERT, sizeof(SKIN_GBUF_MDI_VERT));
    check_spv("bb_skin_gbuf_mdi_mv_vert.spv", SKIN_GBUF_MDI_MV_VERT, sizeof(SKIN_GBUF_MDI_MV_VERT));
    check_spv("bb_skin_gbuf_mdi_opaque_frag.spv", SKIN_GBUF_MDI_OPAQUE_FRAG,
              sizeof(SKIN_GBUF_MDI_OPAQUE_FRAG));
    check_spv("bb_skin_gbuf_mdi_opaque_mv_frag.spv", SKIN_GBUF_MDI_OPAQUE_MV_FRAG,
              sizeof(SKIN_GBUF_MDI_OPAQUE_MV_FRAG));
    check_spv("bb_skin_gbuf_mdi_cutout_frag.spv", SKIN_GBUF_MDI_CUTOUT_FRAG,
              sizeof(SKIN_GBUF_MDI_CUTOUT_FRAG));
    check_spv("bb_skin_gbuf_mdi_cutout_mv_frag.spv", SKIN_GBUF_MDI_CUTOUT_MV_FRAG,
              sizeof(SKIN_GBUF_MDI_CUTOUT_MV_FRAG));
    check_spv("bb_skin_vel_mdi_vert.spv", SKIN_VEL_MDI_VERT, sizeof(SKIN_VEL_MDI_VERT));
    check_spv("bb_skin_vel_mdi_frag.spv", SKIN_VEL_MDI_FRAG, sizeof(SKIN_VEL_MDI_FRAG));
    std::printf(
        "[test_gpu_skinning] 3. spirv-val --target-env vulkan1.3 (GPU_SKINNING_COMP + "
        "SKIN_SHADOW_MDI_VERT + 4x SKIN_SHADOW_CUTOUT_* + 6x SKIN_GBUF_MDI_* + 2x SKIN_VEL_MDI_*) PASS\n");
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
    Vulkan::Runtime runtime(instance, scheduler);
    TestMeshEntrySkinnedPredicateAndCollector(instance, scheduler, runtime);
    const vk::Device dev = instance.GetDevice();

    const std::array<vk::DescriptorSetLayoutBinding, 5> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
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

    std::vector<u32> wg_map;
    for (u32 ti = 0u; ti < static_cast<u32>(tasks.size()); ++ti) {
        const u32 wgs =
            (tasks[ti].vertex_count + kGpuSkinningWorkgroupSize - 1u) / kGpuSkinningWorkgroupSize;
        for (u32 c = 0u; c < wgs; ++c) {
            wg_map.push_back(PackGpuSkinWgMap(ti, c));
        }
    }
    VideoCore::Buffer wg_map_buf(instance, 0, wg_map.size() * sizeof(u32),
                                 VideoCore::MemoryType::Stream, "TestSkinWgMap");
    std::memcpy(wg_map_buf.mapped_data.data(), wg_map.data(), wg_map.size() * sizeof(u32));
    wg_map_buf.Flush(0u, wg_map.size() * sizeof(u32));

    GpuSkinPushConstants pc{};
    pc.task_count = static_cast<u32>(tasks.size());
    pc.total_vertices = kTotalVerts;
    pc.max_output_verts = kTotalVerts; // Strict cap: canary zone [kTotalVerts..kDstAllocVerts) must stay 0xCAFEBABE!
    pc.max_bones = static_cast<u32>(bones.size());
    pc.flags = 1u;
    pc.total_workgroups = static_cast<u32>(wg_map.size());

    const vk::Buffer th = tasks_buf.Handle();
    const vk::Buffer bh = bones_buf.Handle();
    const vk::Buffer ddh = dst_dev_buf.Handle();
    const vk::Buffer drh = dst_rb_buf.Handle();
    const vk::Buffer sdh = stats_dev_buf.Handle();
    const vk::Buffer srh = stats_rb_buf.Handle();
    const vk::Buffer wmh = wg_map_buf.Handle();
    const vk::Pipeline ph = *pipeline;
    const vk::PipelineLayout plh = *pipe_layout;
    const u32 groups_x = static_cast<u32>(wg_map.size());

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

        const std::array<vk::DescriptorBufferInfo, 5> infos{{
            {th, 0u, VK_WHOLE_SIZE},
            {bh, 0u, VK_WHOLE_SIZE},
            {ddh, 0u, VK_WHOLE_SIZE},
            {sdh, 0u, sizeof(GpuSkinStatsGpu)},
            {wmh, 0u, VK_WHOLE_SIZE},
        }};
        std::array<vk::WriteDescriptorSet, 5> writes{};
        for (u32 b = 0u; b < 5u; ++b) {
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

static void TestStep32B1GbufContractsAndAudit() {
    // 1. BB_GPU_SKIN_GBUF env parser (Step 3.2E: default Active on `beta`, 0/off/false -> Off).
    assert(ParseGpuSkinGbufModeString(nullptr) == GpuSkinGbufMode::Active);
    assert(ParseGpuSkinGbufModeString("") == GpuSkinGbufMode::Active);
    assert(ParseGpuSkinGbufModeString("0") == GpuSkinGbufMode::Off);
    assert(ParseGpuSkinGbufModeString("off") == GpuSkinGbufMode::Off);
    assert(ParseGpuSkinGbufModeString("OFF") == GpuSkinGbufMode::Off);
    assert(ParseGpuSkinGbufModeString("false") == GpuSkinGbufMode::Off);
    assert(ParseGpuSkinGbufModeString("FALSE") == GpuSkinGbufMode::Off);
    assert(ParseGpuSkinGbufModeString("bogus") == GpuSkinGbufMode::Active);
    assert(ParseGpuSkinGbufModeString("1") == GpuSkinGbufMode::Active);
    assert(ParseGpuSkinGbufModeString("on") == GpuSkinGbufMode::Active);
    assert(ParseGpuSkinGbufModeString("2") == GpuSkinGbufMode::Audit);
    assert(ParseGpuSkinGbufModeString("audit") == GpuSkinGbufMode::Audit);
    assert(ParseGpuSkinGbufModeString("dryrun") == GpuSkinGbufMode::Audit);

    // 2. Sealed std430 ABI sizes & alignments (0 B added to GpuSkinnedVertex = 32 B).
    static_assert(sizeof(GpuSkinnedVertex) == 32u);
    static_assert(sizeof(GpuSkinGbufDrawDesc) == 64u);
    static_assert(alignof(GpuSkinGbufDrawDesc) == 16u);
    static_assert(sizeof(GpuSkinGbufEntityCb) == 96u);
    static_assert(alignof(GpuSkinGbufEntityCb) == 16u);

    // 3. FLVER2 UV0/UV1 & Color layout scanner (`DXGI 14` / `DXGI 38`, `COLOR1` priority over `COLOR0`).
    auto make_ve = [](u32 sem, u32 sidx, u32 fmt, u32 boff) {
        std::array<u8, 0x1cu> b{};
        std::memcpy(b.data() + 0x00u, &sem, 4u);
        std::memcpy(b.data() + 0x04u, &sidx, 4u);
        std::memcpy(b.data() + 0x08u, &fmt, 4u);
        std::memcpy(b.data() + 0x10u, &boff, 4u);
        return b;
    };
    {
        // 1-stream 44 B: UV S16x4@32 + COLOR0@24 + COLOR1@28 -> must pick COLOR1 (sidx=1@28)!
        std::vector<u8> elems;
        auto push = [&](const std::array<u8, 0x1cu>& e) {
            elems.insert(elems.end(), e.begin(), e.end());
        };
        push(make_ve(0u, 0u, kFlverDxgiPosR32G32B32Float, 0u));
        push(make_ve(kFlverSemanticColor, 0u, kFlverDxgiUnormU8x4, 24u));
        push(make_ve(kFlverSemanticColor, 1u, kFlverDxgiUnormU8x4, 28u));
        push(make_ve(kFlverSemanticUv, 0u, kFlverDxgiUvS16x4, 32u));

        GpuSkinGbufVfmt vf{};
        ScanGpuSkinGbufVertexElems(elems.data(), 4u, 44u, false, vf);
        assert(vf.has_uv && vf.uv_is_pair && !vf.uv_stream1 && vf.uv_off == 32u &&
               vf.uv_fmt == kFlverDxgiUvS16x4);
        assert(vf.has_color && !vf.color_stream1 && vf.color_sidx == 1u && vf.color_off == 28u);

        const u32 packed = PackGpuSkinGbufVfmtMeta(vf);
        const GpuSkinGbufVfmt rt = UnpackGpuSkinGbufVfmtMeta(packed);
        assert(rt.has_uv == vf.has_uv && rt.uv_is_pair == vf.uv_is_pair &&
               rt.uv_stream1 == vf.uv_stream1 && rt.uv_off == vf.uv_off &&
               rt.uv_fmt == vf.uv_fmt && rt.has_color == vf.has_color &&
               rt.color_stream1 == vf.color_stream1 && rt.color_sidx == vf.color_sidx &&
               rt.color_off == vf.color_off);
    }
    {
        // 2-stream: Stream 0 has COLOR0 only, Stream 1 has DXGI 38 UV S16x2@8.
        std::vector<u8> s0, s1;
        auto e0 = make_ve(kFlverSemanticColor, 0u, kFlverDxgiUnormU8x4, 16u);
        auto e1 = make_ve(kFlverSemanticUv, 0u, kFlverDxgiUvS16x2, 8u);
        s0.insert(s0.end(), e0.begin(), e0.end());
        s1.insert(s1.end(), e1.begin(), e1.end());

        GpuSkinGbufVfmt vf{};
        ScanGpuSkinGbufVertexElems(s0.data(), 1u, 24u, false, vf);
        ScanGpuSkinGbufVertexElems(s1.data(), 1u, 16u, true, vf);
        assert(vf.has_uv && !vf.uv_is_pair && vf.uv_stream1 && vf.uv_off == 8u &&
               vf.uv_fmt == kFlverDxgiUvS16x2);
        assert(vf.has_color && !vf.color_stream1 && vf.color_sidx == 0u && vf.color_off == 16u);
        const GpuSkinGbufVfmt rt = UnpackGpuSkinGbufVfmtMeta(PackGpuSkinGbufVfmtMeta(vf));
        assert(rt.uv_stream1 && !rt.uv_is_pair && rt.uv_off == 8u && rt.color_off == 16u);
    }
    {
        // Missing UV -> rejected cleanly.
        auto e0 = make_ve(0u, 0u, kFlverDxgiPosR32G32B32Float, 0u);
        GpuSkinGbufVfmt vf{};
        ScanGpuSkinGbufVertexElems(e0.data(), 1u, 20u, false, vf);
        assert(!vf.has_uv && !vf.has_color);
    }

    // 4. `.spx` shader family classifier (`OpaqueIbl` / `CutoutIbl` vs SSS/Skin/Hair/Eye/Emi/DOL).
    auto classify = [](const std::u16string& s, u32 mf, u32 i8c) {
        GpuSkinGbufBucket b = GpuSkinGbufBucket::Fallback;
        u8 rk = 99u;
        bool cm = false;
        ClassifyGpuSkinGbufSpx(s.c_str(), s.size(), mf, i8c, b, rk, cm);
        return std::tuple{b, rk, cm};
    };
    {
        auto [b, rk, cm] = classify(u"GXFlver_ColDifSpcBumpIbl.spx", 1u, 0u);
        assert(b == GpuSkinGbufBucket::OpaqueIbl && rk == 0u && !cm);
    }
    {
        auto [b, rk, cm] = classify(u"GXFlver_ColDifSpcBumpIbl_Bloody_Cm.spx", 1u, 0u);
        assert(b == GpuSkinGbufBucket::OpaqueIbl && rk == 0u && cm);
    }
    {
        auto [b, rk, cm] = classify(u"GXFlver_ColDifSpcBumpIbl_Bloody_Cm_Cloth.spx", 1u, 0u);
        assert(b == GpuSkinGbufBucket::OpaqueIbl && rk == 0u && cm);
    }
    {
        auto [b, rk, cm] = classify(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", 4u, 0u);
        assert(b == GpuSkinGbufBucket::CutoutIbl && rk == 0u && !cm);
    }
    {
        auto [b, rk, cm] = classify(u"GXFlver_ColDifSpcBumpIbl_BlC.spx", 1u, 1u);
        assert(b == GpuSkinGbufBucket::CutoutIbl && rk == 0u && !cm);
    }
    {
        // Excluded character shaders & static DOL shaders stay on legacy
        // (including specialized `_Burn`, `_Decal`, and `_ZFeather` `.ppo` variants).
        const std::array<std::u16string, 10> excluded{
            u"GXFlver_ColDifSpcBumpIbl_SSS_Bloody.spx",
            u"GXFlver_ColDifSpcBumpIbl_Skin.spx",
            u"GXFlver_ColDifSpcBumpIbl_Hair.spx",
            u"GXFlver_ColDifSpcBumpIbl_Eye.spx",
            u"GXFlver_ColDifSpcBumpIbl_Emi.spx",
            u"GXFlver_ColDifSpcBumpIbl_Ghost.spx",
            u"GXFlver_ColDifSpcBumpDOL.spx",
            u"GXFlver_ColDifSpcBumpIbl_Burn.spx",
            u"GXFlver_ColDifSpcBumpIbl_Decal.spx",
            u"GXFlver_ColDifSpcBumpIbl_ZFeather.spx",
        };
        for (const auto& spx : excluded) {
            auto [b, rk, cm] = classify(spx, 1u, 0u);
            assert(b == GpuSkinGbufBucket::Fallback && rk == 2u);
        }
        // Unsupported matFlags (`2` anim, `0x08` translucent, `0x80` emi).
        for (u32 mf : {2u, 8u, 0x40u, 0x80u}) {
            auto [b, rk, cm] = classify(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", mf, 0u);
            assert(b == GpuSkinGbufBucket::Fallback && rk == 1u);
        }
    }

    // 4b. Dual EnvMap IBL blend weights (`T#30` env0 = (1 - blend) * scale0, `T#31` env1 = blend * scale1).
    {
        // 99% case: blend == 0.0 -> 100% live primary zone cubemap (env0), 0% secondary/default (env1).
        constexpr auto w0 = ComputeGpuSkinEnvBlendWeights(0.0f, 1.5f, 0.8f);
        static_assert(w0[0] == 1.5f && w0[1] == 0.0f);

        // Full secondary blend: blend == 1.0 -> 0% env0, 100% env1.
        constexpr auto w1 = ComputeGpuSkinEnvBlendWeights(1.0f, 1.5f, 0.8f);
        static_assert(w1[0] == 0.0f && w1[1] == 0.8f);

        // Partial zone transition: blend == 0.25 -> 0.75 * scale0, 0.25 * scale1.
        constexpr auto wq = ComputeGpuSkinEnvBlendWeights(0.25f, 2.0f, 0.4f);
        assert(std::fabs(wq[0] - 1.5f) < 1e-6f);
        assert(std::fabs(wq[1] - 0.1f) < 1e-6f);
    }

    // 5. Sealed Main Scene G-Buffer `stencil_ref` (`game_engine_adhoc_gx.cpp:4862-4872`,
    //    `boot.bin` `0x225278d` + `0x0e578f0`) — all `0x08..0x0f` admitted via dynamic stencil ref.
    assert(ComputeBloodborneGbufStencilRef(true, false, false, false) == 0x09u);
    assert(ComputeBloodborneGbufStencilRef(true, true, false, false) == 0x08u);
    assert(ComputeBloodborneGbufStencilRef(true, false, true, false) == 0x0bu);
    assert(ComputeBloodborneGbufStencilRef(true, true, true, false) == 0x0au);
    assert(ComputeBloodborneGbufStencilRef(true, true, false, true) == 0x0cu);
    assert(ComputeBloodborneGbufStencilRef(true, false, true, true) == 0x0du);
    assert(ComputeBloodborneGbufStencilRef(false, false, false, false) == 0x08u);

    for (u32 r = 0u; r < 256u; ++r) {
        const bool expected = (r >= 0x08u && r <= 0x0fu);
        assert(IsValidBloodborneGbufStencilRef(static_cast<u8>(r)) == expected);
    }
    {
        GpuSkinGbufAuditStats st_check{};
        const std::array<u8, 6> samples{0x08u, 0x09u, 0x0au, 0x0bu, 0x0cu, 0x0du};
        for (u8 r : samples) {
            assert(IsValidBloodborneGbufStencilRef(r));
            ++st_check.eligible_opaque;
            ++st_check.st_hist[static_cast<std::size_t>(r - 0x08u)];
        }
        u64 hist_sum = 0u;
        for (u64 c : st_check.st_hist) hist_sum += c;
        assert(hist_sum == st_check.eligible_opaque + st_check.eligible_cutout);
        assert(st_check.st_hist[0] == 1u && st_check.st_hist[1] == 1u &&
               st_check.st_hist[4] == 1u && st_check.st_hist[5] == 1u);
    }

    // 6. Deterministic per-vertex Character Motion Vectors (`RT7` `0xBF` `RG32UI` contract).
    {
        const float cur[4] = {0.25f, -0.5f, 0.5f, 1.0f};
        const float prev[4] = {0.50f, -0.25f, 0.5f, 1.0f};
        const auto invalid =
            ComputeDeterministicMotionSampleCpu(cur, prev, 0.5f, 0.5f, 0.5f, /*prev_valid=*/false);
        assert(!invalid.valid && invalid.depth_bits == 0xBF800000u && invalid.dx_px == 0.0f &&
               invalid.dy_px == 0.0f);

        const auto still =
            ComputeDeterministicMotionSampleCpu(cur, cur, 0.5f, 0.5f, 0.5f, /*prev_valid=*/true);
        assert(still.valid && std::fabs(still.dx_px) < 1e-6f && std::fabs(still.dy_px) < 1e-6f &&
               still.depth_bits == 0x3F000000u);

        const auto moved =
            ComputeDeterministicMotionSampleCpu(cur, prev, 0.5f, -0.5f, 0.25f, /*prev_valid=*/true);
        // prev_ndc - cur_ndc = (+0.25, +0.25); scaled by (0.5, -0.5) = (+0.125, -0.125).
        assert(moved.valid);
        assert(std::fabs(moved.dx_px - 0.125f) < 1e-5f);
        assert(std::fabs(moved.dy_px + 0.125f) < 1e-5f);
        assert(moved.depth_bits == 0x3E800000u); // 0.25f

        const float behind[4] = {0.1f, 0.1f, 0.1f, -0.5f};
        const auto bad_w =
            ComputeDeterministicMotionSampleCpu(cur, behind, 0.5f, 0.5f, 0.5f, /*prev_valid=*/true);
        assert(!bad_w.valid && bad_w.depth_bits == 0xBF800000u);
    }

    std::printf(
        "[test_gpu_skinning] 5. Step 3.2B-1 Skinned G-Buffer MDI contracts PASS "
        "(env=Off, UV S16x4/S16x2 + COLOR1 priority, 64B DrawDesc / 96B EntityCb, "
        "SPX classifier, stencil=0x08..0x0f, RT7 0xBF deterministic MV)\n");
}

static void TestStep32B2ActiveSkinGbufMdi() {
    // 1. Sealed ABI sizes & alignments for Active Skinned G-Buffer MDI.
    static_assert(sizeof(GpuSkinGbufDrawDesc) == 64u);
    static_assert(sizeof(GpuSkinGbufEntityCb) == 96u);
    static_assert(sizeof(GpuSkinGbufFrameUbo) == 176u);
    static_assert(sizeof(GpuSkinGbufFrameSubmit) == 104u);

    // 2. PaintTex blood/mud blend formula (`ps_e21e283a` / `ps_70bb42af` 1:1):
    //    fallback `(0,0,0,1)` + `(0,0)` MUST be an exact algebraic no-op for ANY `det_w`.
    {
        const float base_rgb[3] = {0.42f, 0.31f, 0.24f};
        const float f0_base[3] = {0.06f, 0.05f, 0.04f};
        const float shin_x = 0.35f;
        const float gloss_scale = 0.8f;
        const float fb_alb[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const float fb_gs[2] = {0.0f, 0.0f};
        for (float det_w : {0.0f, 0.5f, 1.0f}) {
            const auto out = EvaluateSkinPaintBlendCpu(base_rgb, f0_base, shin_x, gloss_scale,
                                                       det_w, fb_alb, fb_gs);
            for (int c = 0; c < 3; ++c) {
                assert(std::fabs(out.albedo[c] - base_rgb[c]) < 1e-6f);
                assert(std::fabs(out.f0[c] - f0_base[c]) < 1e-6f);
            }
            assert(std::fabs(out.gloss - shin_x * gloss_scale) < 1e-6f);
        }

        // Real blood spatter (`paint_alb=(0.35, 0.01, 0.01, 0.25)`, `paint_gs=(0.8, 0.2)`):
        // darkens G/B, boosts red relative to G/B, increases wet gloss & F0!
        const float blood_alb[4] = {0.35f, 0.01f, 0.01f, 0.25f};
        const float blood_gs[2] = {0.8f, 0.2f};
        const auto dry = EvaluateSkinPaintBlendCpu(base_rgb, f0_base, shin_x, gloss_scale, 0.0f,
                                                   blood_alb, blood_gs);
        const auto bloody = EvaluateSkinPaintBlendCpu(base_rgb, f0_base, shin_x, gloss_scale, 1.0f,
                                                      blood_alb, blood_gs);
        assert(bloody.albedo[0] > dry.albedo[0]);     // 0.25*0.42 + 0.35 = 0.455 > 0.42
        assert(bloody.albedo[1] < dry.albedo[1]);     // 0.25*0.31 + 0.01 = 0.0875 < 0.31
        assert(bloody.albedo[2] < dry.albedo[2]);     // 0.25*0.24 + 0.01 = 0.070 < 0.24
        assert(bloody.gloss > dry.gloss);             // (0.25*0.35 + 0.8)*0.8 > 0.35*0.8
        assert(std::fabs(bloody.f0[0] - (0.25f * 0.06f + 0.04f)) < 1e-6f);
    }

    // 3. Draw sort ordering strictly minimizes PSO -> StencilRef -> IB switches.
    {
        std::vector<GpuSkinGbufSortKey> keys{
            {2u, 1u, 0x09u, 1u, 0x200ULL, 0x0u},
            {1u, 0u, 0x09u, 0u, 0x100ULL, 0x40u},
            {1u, 0u, 0x08u, 0u, 0x300ULL, 0x0u},
            {1u, 1u, 0x08u, 0u, 0x100ULL, 0x0u},
            {1u, 0u, 0x09u, 0u, 0x100ULL, 0x0u},
            {2u, 0u, 0x09u, 0u, 0x100ULL, 0x0u},
        };
        std::sort(keys.begin(), keys.end(), GpuSkinGbufSortLess);
        assert(keys[0].bucket == 1u && keys[0].cull_none == 0u && keys[0].stencil_ref == 0x08u);
        assert(keys[1].bucket == 1u && keys[1].cull_none == 0u && keys[1].stencil_ref == 0x09u &&
               keys[1].ib_offset == 0x0u);
        assert(keys[2].bucket == 1u && keys[2].cull_none == 0u && keys[2].stencil_ref == 0x09u &&
               keys[2].ib_offset == 0x40u);
        assert(keys[3].bucket == 1u && keys[3].cull_none == 1u);
        assert(keys[4].bucket == 2u && keys[4].cull_none == 0u);
        assert(keys[5].bucket == 2u && keys[5].cull_none == 1u);
    }

    // 4. Live Force-Legacy A/B gate matrix (`IsGpuSkinGbufMdiSkipEffective`).
    {
        assert(IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Active, GpuSkinGbufMode::Active,
                                             false));
        assert(!IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Active, GpuSkinGbufMode::Active,
                                              true));
        assert(!IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Active, GpuSkinGbufMode::Audit,
                                              false));
        assert(!IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Active, GpuSkinGbufMode::Off,
                                              false));
        assert(!IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Audit, GpuSkinGbufMode::Active,
                                              false));
        assert(!IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Off, GpuSkinGbufMode::Active,
                                              false));
    }

    // 5. PS4 GCN CompSwizzle DST_SEL validation (`0=Zero, 1=One, 4=Red, 5=Green, 6=Blue, 7=Alpha`).
    {
        constexpr std::array<bool, 8> kExpected{true, true, false, false, true, true, true, true};
        for (u32 s = 0u; s < 8u; ++s) {
            assert(IsValidGcnCompSwizzle(s) == kExpected[s]);
        }
        assert(!IsValidGcnCompSwizzle(8u));
        assert(!IsValidGcnCompSwizzle(255u));
    }

    // 6. 4-slot `GXPaintDecalTarget::paint_pairs[0..3]` slot selector (`resolvedMat + 0xe4`):
    //    - Hunter `use_shared_rt = 0`: slot 0 holds both `alb` & `spec`, slots 1..3 are no-op.
    //    - Multi-slot models (`0..3`): each slot selects its own `(alb, spec)` pair.
    //    - OOB (`>= 4`): safely returns `kGpuSkinPaintNoopPair` (`(1u << 16u)`).
    {
        const u32 hunter_pairs[kMaxGpuSkinPaintSlotsPerEntity] = {
            (3u << 16u) | 2u,
            kGpuSkinPaintNoopPair,
            kGpuSkinPaintNoopPair,
            kGpuSkinPaintNoopPair,
        };
        assert(SelectGpuSkinPaintSlot(0u) == 0u);
        assert(SelectGpuSkinPaintSlot(1u) == 1u);
        assert(SelectGpuSkinPaintSlot(3u) == 3u);
        assert(SelectGpuSkinPaintSlot(4u) == kMaxGpuSkinPaintSlotsPerEntity);
        assert(SelectGpuSkinPaintSlot(0xFFFFFFFFu) == kMaxGpuSkinPaintSlotsPerEntity);
        assert(ResolveGpuSkinPaintPairForSlot(hunter_pairs, SelectGpuSkinPaintSlot(0u)) ==
               ((3u << 16u) | 2u));
        assert(ResolveGpuSkinPaintPairForSlot(hunter_pairs, SelectGpuSkinPaintSlot(1u)) ==
               kGpuSkinPaintNoopPair);
        assert(ResolveGpuSkinPaintPairForSlot(hunter_pairs, SelectGpuSkinPaintSlot(4u)) ==
               kGpuSkinPaintNoopPair);

        const u32 multi_pairs[kMaxGpuSkinPaintSlotsPerEntity] = {
            (3u << 16u) | 2u,
            (5u << 16u) | 4u,
            (7u << 16u) | 6u,
            (9u << 16u) | 8u,
        };
        for (u32 s = 0u; s < kMaxGpuSkinPaintSlotsPerEntity; ++s) {
            const u32 expected = ((3u + s * 2u) << 16u) | (2u + s * 2u);
            assert(ResolveGpuSkinPaintPairForSlot(multi_pairs, SelectGpuSkinPaintSlot(s)) ==
                   expected);
        }
        assert(ResolveGpuSkinPaintPairForSlot(multi_pairs, SelectGpuSkinPaintSlot(99u)) ==
               kGpuSkinPaintNoopPair);
    }

    std::printf(
        "[test_gpu_skinning] 6. Step 3.2B-2 Active Skinned G-Buffer MDI PASS "
        "(ABI packing, PaintTex 4-slot + no-op/blood blend, PSO/stencil/IB sort, live Force-Legacy, "
        "GCN CompSwizzle 0..7)\n");
}

static void TestStep32CSkinnedShadowCutout() {
    // 1. Env toggle `BB_GPU_SKIN_SHADOW_CUTOUT` (defaults to true when unset/empty).
    assert(ParseGpuSkinShadowCutoutString(nullptr));
    assert(ParseGpuSkinShadowCutoutString(""));
    assert(ParseGpuSkinShadowCutoutString("1"));
    assert(ParseGpuSkinShadowCutoutString("on"));
    assert(!ParseGpuSkinShadowCutoutString("0"));
    assert(!ParseGpuSkinShadowCutoutString("off"));
    assert(!ParseGpuSkinShadowCutoutString("OFF"));
    assert(!ParseGpuSkinShadowCutoutString("false"));
    assert(!ParseGpuSkinShadowCutoutString("FALSE"));

    // 2. Sealed 48-byte `GpuSkinShadowCutoutDrawDesc` ABI (std430 1:1 with `skin_shadow_cutout_mdi.vert`).
    static_assert(sizeof(GpuSkinShadowCutoutDrawDesc) == 48u);
    static_assert(alignof(GpuSkinShadowCutoutDrawDesc) == 16u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, src_vb0_bda) == 0u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, src_vb1_bda) == 8u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, skinned_vtx_off) == 16u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, bindless_mat_id) == 20u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, vfmt_meta) == 24u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, vb_strides_packed) == 28u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, draw_flags) == 32u);
    static_assert(offsetof(GpuSkinShadowCutoutDrawDesc, pad) == 36u);

    // 3. `IsGpuSkinShadowCutoutMaterial`: admits `ColDifSpcBumpIbl` cutout variants (incl.
    //    `_Bloody`, `_BlC`, `_Cm`, `_Df`, `_Cloth`) while rejecting Hair/Eye/TrIbl/Mul/Ghost/Opaque.
    auto check_cut = [](const std::u16string& s, u32 mf, u32 aflag) {
        return IsGpuSkinShadowCutoutMaterial(s.c_str(), s.size(), mf, aflag);
    };
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl.spx", 4u, 0u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", 4u, 0u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_BlC.spx", 4u, 0u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody_Cm.spx", 4u, 0u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody_Df_Cm.spx", 4u, 0u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody_Cm_Cloth.spx", 4u, 0u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", 1u, 1u));
    assert(check_cut(u"GXFlver_ColDifSpcBumpIbl_Emi.spx", 0x80u, 1u));

    // Opaque & non-cutout mat_flags MUST return false (handled by opaque path or legacy).
    assert(!check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", 1u, 0u));
    assert(!check_cut(u"GXFlver_ColDifSpcBumpIbl_Emi.spx", 0x80u, 0u));
    assert(!check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", 2u, 0u));
    assert(!check_cut(u"GXFlver_ColDifSpcBumpIbl_Bloody.spx", 8u, 0u));
    assert(!IsGpuSkinShadowCutoutMaterial(nullptr, 0u, 4u, 0u));

    // Excluded `.spx` shaders (vertex-alpha hair/eyes/translucent/special) stay on legacy.
    const std::array<std::u16string, 12> excluded_spx{
        u"GXFlver_ColDifSpcBumpIbl_Hair.spx",
        u"GXFlver_ColDifSpcBumpIbl_Eye.spx",
        u"GXFlver_ColDifSpcBumpIbl_TrIbl.spx",
        u"GXFlver_ColDifSpcBumpIbl_Mul.spx",
        u"GXFlver_ColDifSpcBumpIbl_Ghost.spx",
        u"GXFlver_ColDifSpcBumpIbl_Water.spx",
        u"GXFlver_ColDifSpcBumpIbl_Grass.spx",
        u"GXFlver_ColDifSpcBumpIbl_Snow.spx",
        u"GXFlver_ColDifSpcBumpIbl_Displacement.spx",
        u"GXFlver_ColDifSpcBumpIbl_SOPos.spx",
        u"FRPG_ColDifSpcBumpIbl.spx",
        u"GXFlver_ColDifSpcBumpDOL.spx",
    };
    for (const auto& s : excluded_spx) {
        assert(!check_cut(s, 4u, 0u));
        assert(!check_cut(s, 1u, 1u));
    }

    // 4. `ComputeGpuSkinShadowViewPipelineReqs`: mixed opaque + cutout + torch overlay ONLY on opaque!
    {
        struct FakeMixedShadowDraw {
            u8 is_cutout{0u};
            u8 cull_none{0u};
            u32 index_count{0u};
        };
        // Cutout local draw with `index_count == 3306` MUST NOT trigger opaque torch overlay!
        const std::array<FakeMixedShadowDraw, 1> cut_3306{{{1u, 0u, 3306u}}};
        const auto req_cut_only = ComputeGpuSkinShadowViewPipelineReqs(cut_3306, /*is_local=*/true);
        assert(!req_cut_only.need_back && !req_cut_only.need_none);
        assert(req_cut_only.need_cutout_back && !req_cut_only.need_cutout_none);
        assert(req_cut_only.cutout_draws == 1u && req_cut_only.total_indices == 3306u);

        // Mixed local view: opaque torch (3306 -> back + none) + cutout back + cutout none.
        const std::array<FakeMixedShadowDraw, 3> mixed{{
            {0u, 0u, 3306u},
            {1u, 0u, 900u},
            {1u, 1u, 450u},
        }};
        const auto req_mix = ComputeGpuSkinShadowViewPipelineReqs(mixed, /*is_local=*/true);
        assert(req_mix.need_back && req_mix.need_none);
        assert(req_mix.need_cutout_back && req_mix.need_cutout_none);
        assert(req_mix.cutout_draws == 2u && req_mix.total_indices == 4656u);
    }

    // 5. `GpuSkinShadowDrawSortLess`: strictly orders all opaque (`is_cutout=0`) BEFORE all cutout
    //    (`is_cutout=1`), then `cull_none`, `ib_handle_raw`, `ib_offset`, `is_u32`.
    {
        std::vector<GpuSkinShadowSortKey> keys{
            {1u, 1u, 1u, 0x200ULL, 0x0u},
            {0u, 1u, 0u, 0x100ULL, 0x0u},
            {1u, 0u, 0u, 0x300ULL, 0x0u},
            {0u, 0u, 1u, 0x100ULL, 0x40u},
            {1u, 0u, 0u, 0x100ULL, 0x80u},
            {0u, 0u, 0u, 0x100ULL, 0x40u},
        };
        std::sort(keys.begin(), keys.end(), GpuSkinShadowDrawSortLess);
        assert(keys[0].is_cutout == 0u && keys[0].cull_none == 0u && keys[0].is_u32 == 0u);
        assert(keys[1].is_cutout == 0u && keys[1].cull_none == 0u && keys[1].is_u32 == 1u);
        assert(keys[2].is_cutout == 0u && keys[2].cull_none == 1u);
        assert(keys[3].is_cutout == 1u && keys[3].cull_none == 0u &&
               keys[3].ib_handle_raw == 0x100ULL);
        assert(keys[4].is_cutout == 1u && keys[4].cull_none == 0u &&
               keys[4].ib_handle_raw == 0x300ULL);
        assert(keys[5].is_cutout == 1u && keys[5].cull_none == 1u);
    }

    std::printf(
        "[test_gpu_skinning] 7. Step 3.2C Skinned Cutout Shadow MDI PASS "
        "(env, 48B ABI, cutout SPX classifier, opaque+cutout pipe reqs, shadow sort order)\n");
}

static void TestStep32EMaterialRetirementTombstone() {
    // Step 3.2E: Race-free 2-phase tombstone state machine (`EvaluateGpuSkinMatRetireStep`).
    //   - Live within grace window (<= 120 frames): Keep
    //   - Exceeds grace (> 120 frames, retired_unlisted_frame == 0): Phase 1 UnlistPhase1
    //   - During 4-frame drain (+0..+3 frames after unlist): Keep (slot remains alive for in-flight CPU 1/2!)
    //   - Revival before +4: clearing `retired_unlisted_frame = 0` & refreshing `last_used_frame` -> Keep
    //   - At >= +4 frames after unlist: Phase 2 ReleasePhase2
    //   - Shutdown (`release_all == true`): immediate ReleasePhase2 regardless of timestamps
    constexpr u64 kGrace = kGpuSkinMatRetireGraceFrames;
    constexpr u64 kDrain = kGpuSkinMatTombstoneDrainFrames;
    static_assert(kGrace == 120ULL && kDrain == 4ULL);

    const u64 last_used = 500ULL;
    // Within grace window [500 .. 620] -> Keep.
    assert(EvaluateGpuSkinMatRetireStep(500ULL, last_used, 0ULL, false) ==
           GpuSkinMatRetireAction::Keep);
    assert(EvaluateGpuSkinMatRetireStep(last_used + kGrace, last_used, 0ULL, false) ==
           GpuSkinMatRetireAction::Keep);

    // Frame 621 (> grace) -> Phase 1 unlist (slot stays alive!).
    const u64 unlisted_frame = last_used + kGrace + 1ULL;
    assert(EvaluateGpuSkinMatRetireStep(unlisted_frame, last_used, 0ULL, false) ==
           GpuSkinMatRetireAction::UnlistPhase1);

    // Frames +0, +1, +2, +3 after unlist -> MUST stay Keep so in-flight CPU-1/CPU-2 draws resolve!
    for (u64 d = 0ULL; d < kDrain; ++d) {
        assert(EvaluateGpuSkinMatRetireStep(unlisted_frame + d, last_used, unlisted_frame, false) ==
               GpuSkinMatRetireAction::Keep);
    }

    // Revival on frame +2: clears tombstone (`retired_unlisted_frame = 0`) and updates `last_used`.
    const u64 revived_frame = unlisted_frame + 2ULL;
    assert(EvaluateGpuSkinMatRetireStep(revived_frame, revived_frame, 0ULL, false) ==
           GpuSkinMatRetireAction::Keep);
    assert(EvaluateGpuSkinMatRetireStep(revived_frame + kDrain, revived_frame, 0ULL, false) ==
           GpuSkinMatRetireAction::Keep);

    // Without revival, frame +4 (>= unlisted + drain) -> Phase 2 release & erase!
    assert(EvaluateGpuSkinMatRetireStep(unlisted_frame + kDrain, last_used, unlisted_frame, false) ==
           GpuSkinMatRetireAction::ReleasePhase2);
    assert(EvaluateGpuSkinMatRetireStep(unlisted_frame + kDrain + 10ULL, last_used, unlisted_frame,
                                        false) == GpuSkinMatRetireAction::ReleasePhase2);

    // Shutdown `release_all = true` always releases immediately.
    assert(EvaluateGpuSkinMatRetireStep(500ULL, 500ULL, 0ULL, true) ==
           GpuSkinMatRetireAction::ReleasePhase2);
    assert(EvaluateGpuSkinMatRetireStep(unlisted_frame + 1ULL, last_used, unlisted_frame, true) ==
           GpuSkinMatRetireAction::ReleasePhase2);

    std::printf(
        "[test_gpu_skinning] 8. Step 3.2E Default-ON & 2-Phase Material Tombstone PASS\n");
}

static void TestUnifiedDrawAndSkinGbufBisector() {
    // 1. Unified Draw & MDI Bisector backend routing:
    //    - OFF => all 3 backends (legacy, static_mdi, skin_mdi) MUST be false.
    //    - ON  =>
    //        * 0..4 (All Legacy / Legacy G-Buffer / VFX / Shadows / Decals 5-MRT) -> legacy ONLY
    //        * 5 (Static World G-Buffer MDI) -> static_mdi ONLY
    //        * 6 (Characters & NPC Skinned G-Buffer MDI) -> skin_mdi ONLY
    //        * 7 (ALL DRAWS Active Mode, force_legacy_all=false) -> ALL 3 backends simultaneously!
    //        * 7 (ALL DRAWS Force Legacy, force_legacy_all=true) -> legacy ONLY
    {
        for (int f = -2; f <= 8; ++f) {
            const auto off0 = BbUnifiedBisect::ComputeBackends(false, f, false);
            const auto off1 = BbUnifiedBisect::ComputeBackends(false, f, true);
            assert(!off0.legacy_enabled && !off0.static_mdi_enabled && !off0.skin_mdi_enabled);
            assert(!off1.legacy_enabled && !off1.static_mdi_enabled && !off1.skin_mdi_enabled);
        }
        for (int f = 0; f < BbUnifiedBisect::kFilterCount; ++f) {
            const auto st = BbUnifiedBisect::ComputeBackends(true, f, false);
            if (f == BbUnifiedBisect::kFilterAllEverything) {
                assert(st.legacy_enabled && st.static_mdi_enabled && st.skin_mdi_enabled);
                const auto fl = BbUnifiedBisect::ComputeBackends(true, f, true);
                assert(fl.legacy_enabled && !fl.static_mdi_enabled && !fl.skin_mdi_enabled);
            } else if (f == BbUnifiedBisect::kFilterStaticGbufMdi) {
                assert(st.static_mdi_enabled && !st.legacy_enabled && !st.skin_mdi_enabled);
            } else if (f == BbUnifiedBisect::kFilterSkinnedGbufMdi) {
                assert(st.skin_mdi_enabled && !st.legacy_enabled && !st.static_mdi_enabled);
            } else {
                assert(st.legacy_enabled && !st.static_mdi_enabled && !st.skin_mdi_enabled);
            }
            // Combo bijection check across all 8 logical modes.
            const int cidx = BbUnifiedBisect::FilterToComboIndex(f);
            assert(cidx >= 0 && cidx < BbUnifiedBisect::kFilterCount);
            assert(BbUnifiedBisect::ComboIndexToFilter(cidx) == f);
        }
        // Verify pure unified range splitting & ordinal classification across Legacy + Static + Skin.
        {
            // Legacy=10, Static=5, Skin=3 -> Total=18: [1..10]=Leg, [11..15]=Static, [16..18]=Skin.
            constexpr auto all = BbUnifiedBisect::SplitUnifiedRange(1, 18, 10, 5, 3);
            static_assert(all.leg_min == 1 && all.leg_max == 10);
            static_assert(all.smdi_min == 1 && all.smdi_max == 5);
            static_assert(all.skmdi_min == 1 && all.skmdi_max == 3);

            constexpr auto empty = BbUnifiedBisect::SplitUnifiedRange(0, 0, 10, 5, 3);
            static_assert(empty.leg_min == 0 && empty.smdi_min == 0 && empty.skmdi_min == 0);

            constexpr auto cross = BbUnifiedBisect::SplitUnifiedRange(8, 16, 10, 5, 3);
            static_assert(cross.leg_min == 8 && cross.leg_max == 10);
            static_assert(cross.smdi_min == 1 && cross.smdi_max == 5);
            static_assert(cross.skmdi_min == 1 && cross.skmdi_max == 1);

            constexpr auto mdi_only = BbUnifiedBisect::SplitUnifiedRange(12, 18, 10, 5, 3);
            static_assert(mdi_only.leg_min == 0 && mdi_only.leg_max == 0);
            static_assert(mdi_only.smdi_min == 2 && mdi_only.smdi_max == 5);
            static_assert(mdi_only.skmdi_min == 1 && mdi_only.skmdi_max == 3);

            constexpr auto no_static = BbUnifiedBisect::SplitUnifiedRange(11, 13, 10, 0, 3);
            static_assert(no_static.leg_min == 0 && no_static.smdi_min == 0);
            static_assert(no_static.skmdi_min == 1 && no_static.skmdi_max == 3);

            constexpr auto c_leg = BbUnifiedBisect::ClassifyUnifiedOrdinal(10, 10, 5, 3);
            static_assert(c_leg.kind == BbUnifiedBisect::UnifiedBackendKind::Legacy &&
                          c_leg.local_ordinal == 10);
            constexpr auto c_smdi = BbUnifiedBisect::ClassifyUnifiedOrdinal(11, 10, 5, 3);
            static_assert(c_smdi.kind == BbUnifiedBisect::UnifiedBackendKind::StaticMdi &&
                          c_smdi.local_ordinal == 1);
            constexpr auto c_skmdi = BbUnifiedBisect::ClassifyUnifiedOrdinal(18, 10, 5, 3);
            static_assert(c_skmdi.kind == BbUnifiedBisect::UnifiedBackendKind::SkinnedMdi &&
                          c_skmdi.local_ordinal == 3);
            constexpr auto c_oob = BbUnifiedBisect::ClassifyUnifiedOrdinal(19, 10, 5, 3);
            static_assert(c_oob.kind == BbUnifiedBisect::UnifiedBackendKind::None &&
                          c_oob.local_ordinal == 0);
        }
        // Verify exact logical combo order: ALL DRAWS, Static MDI, Skinned MDI, Legacy G-Buf, Decals, VFX, Shadow, All Legacy.
        static_assert(BbUnifiedBisect::kFilterCount == 8);
        static_assert(BbUnifiedBisect::kFilterAllEverything == 7);
        assert(BbUnifiedBisect::ComboIndexToFilter(0) == BbUnifiedBisect::kFilterAllEverything);
        assert(BbUnifiedBisect::ComboIndexToFilter(1) == BbUnifiedBisect::kFilterStaticGbufMdi);
        assert(BbUnifiedBisect::ComboIndexToFilter(2) == BbUnifiedBisect::kFilterSkinnedGbufMdi);
        assert(BbUnifiedBisect::ComboIndexToFilter(3) == BbUnifiedBisect::kFilterLegacyGbuf);
        assert(BbUnifiedBisect::ComboIndexToFilter(4) == BbUnifiedBisect::kFilterDecals5Mrt);
        assert(BbUnifiedBisect::ComboIndexToFilter(5) == BbUnifiedBisect::kFilterVfxForward);
        assert(BbUnifiedBisect::ComboIndexToFilter(6) == BbUnifiedBisect::kFilterShadowPasses);
        assert(BbUnifiedBisect::ComboIndexToFilter(7) == BbUnifiedBisect::kFilterAllLegacy);

        // Live BbSettings::Values state transitions.
        BbSettings::Values cfg{};
        assert(!BbUnifiedBisect::IsMasterEnabled(cfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(cfg));

        // ALL DRAWS (7): Active Mode enables all 3 backends simultaneously; Force Legacy switches
        // to Legacy-only and clears ranges; all temp skips reset on filter switch.
        BbUnifiedBisect::ApplyMode(cfg, true, BbUnifiedBisect::kFilterAllEverything, true);
        assert(BbUnifiedBisect::IsAllDrawsFilterActive(cfg));
        assert(BbUnifiedBisect::IsAllDrawsActiveMode(cfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(cfg));
        assert(cfg.dbg_draw_bisect.load() && cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               cfg.dbg_skin_gbuf_bisect_enable.load());
        assert(cfg.dbg_gbuf_mdi_bisect_refresh.exchange(false));
        assert(cfg.dbg_skin_gbuf_bisect_refresh.exchange(false));
        cfg.dbg_bisect_all_min.store(1);
        cfg.dbg_bisect_all_max.store(50);
        BbUnifiedBisect::ApplyAllDrawsForceLegacy(cfg, true);
        assert(BbUnifiedBisect::IsAllEverythingActive(cfg));
        assert(!BbUnifiedBisect::IsAllDrawsActiveMode(cfg));
        assert(cfg.dbg_draw_bisect.load() && !cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               !cfg.dbg_skin_gbuf_bisect_enable.load());
        assert(cfg.dbg_bisect_all_min.load() == 0 && cfg.dbg_bisect_all_max.load() == 0);
        cfg.dbg_bisect_skip_static_gbuf_mdi.store(true);
        cfg.dbg_bisect_skip_skin_gbuf_mdi.store(true);
        cfg.dbg_bisect_skip_clustered_lights.store(true);
        cfg.dbg_bisect_skip_shadow_mdi.store(true);
        cfg.dbg_bisect_skip_native_ao.store(true);
        cfg.dbg_bisect_skip_native_ssr.store(true);
        cfg.dbg_bisect_skip_skin_vel.store(true);

        // Shadow mode with shadow overrides enabled -> clears ALL DRAWS temp skips; switching to Decals (4) clears shadow overrides & ranges.
        BbUnifiedBisect::ApplyMode(cfg, true, BbUnifiedBisect::kFilterShadowPasses, true);
        assert(!BbUnifiedBisect::IsAllDrawsFilterActive(cfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(cfg));
        assert(!cfg.dbg_bisect_all_force_legacy.load() &&
               !cfg.dbg_bisect_skip_static_gbuf_mdi.load() &&
               !cfg.dbg_bisect_skip_skin_gbuf_mdi.load() &&
               !cfg.dbg_bisect_skip_clustered_lights.load() &&
               !cfg.dbg_bisect_skip_shadow_mdi.load() &&
               !cfg.dbg_bisect_skip_native_ao.load() && !cfg.dbg_bisect_skip_native_ssr.load() &&
               !cfg.dbg_bisect_skip_skin_vel.load());
        assert(BbUnifiedBisect::IsMasterEnabled(cfg));
        assert(cfg.dbg_draw_bisect.load() && !cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               !cfg.dbg_skin_gbuf_bisect_enable.load());
        cfg.dbg_draw_skip_shadow_mdi.store(true);
        cfg.dbg_draw_force_legacy_shadows.store(true);
        cfg.dbg_draw_min.store(2);
        cfg.dbg_draw_max.store(5);

        BbUnifiedBisect::ApplyMode(cfg, true, BbUnifiedBisect::kFilterDecals5Mrt, true);
        assert(cfg.dbg_draw_bisect.load() && !cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               !cfg.dbg_skin_gbuf_bisect_enable.load());
        assert(cfg.dbg_draw_filter.load() == BbUnifiedBisect::kFilterDecals5Mrt);
        assert(!cfg.dbg_draw_skip_shadow_mdi.load() && !cfg.dbg_draw_force_legacy_shadows.load());
        assert(cfg.dbg_draw_min.load() == 0 && cfg.dbg_draw_max.load() == 0);

        // Switch to Static MDI (5): legacy off, static on + refresh armed.
        BbUnifiedBisect::ApplyMode(cfg, true, BbUnifiedBisect::kFilterStaticGbufMdi, true);
        assert(!cfg.dbg_draw_bisect.load() && cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               !cfg.dbg_skin_gbuf_bisect_enable.load());
        assert(cfg.dbg_gbuf_mdi_bisect_refresh.exchange(false));
        cfg.dbg_gbuf_mdi_bisect_min.store(3);
        cfg.dbg_gbuf_mdi_bisect_max.store(9);

        // Switch to Skinned MDI (6): static off, skin on + refresh armed, static range reset.
        BbUnifiedBisect::ApplyMode(cfg, true, BbUnifiedBisect::kFilterSkinnedGbufMdi, true);
        assert(!cfg.dbg_draw_bisect.load() && !cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               cfg.dbg_skin_gbuf_bisect_enable.load());
        assert(cfg.dbg_skin_gbuf_bisect_refresh.exchange(false));
        assert(cfg.dbg_gbuf_mdi_bisect_min.load() == 0 && cfg.dbg_gbuf_mdi_bisect_max.load() == 0);
        cfg.dbg_skin_gbuf_bisect_min.store(1);
        cfg.dbg_skin_gbuf_bisect_max.store(4);

        // Master OFF: all 3 backends false and all 3 ranges reset to 0.
        BbUnifiedBisect::ApplyMode(cfg, false, BbUnifiedBisect::kFilterSkinnedGbufMdi, true);
        assert(!BbUnifiedBisect::IsMasterEnabled(cfg));
        assert(!cfg.dbg_draw_bisect.load() && !cfg.dbg_gbuf_mdi_bisect_enable.load() &&
               !cfg.dbg_skin_gbuf_bisect_enable.load());
        assert(cfg.dbg_skin_gbuf_bisect_min.load() == 0 && cfg.dbg_skin_gbuf_bisect_max.load() == 0);
    }

    // 2. Deterministic Skinned G-Buffer MDI bisect key sorting, deduplication & [min..max] skipping.
    {
        const auto k_b1 = MakeGpuSkinGbufBisectKey(0x2000ULL, 0xAAAAULL, 1u, 0u, 300u, 1u, 0u, 0x09u);
        const auto k_a2 = MakeGpuSkinGbufBisectKey(0x1000ULL, 0xBBBBULL, 2u, 120u, 600u, 2u, 1u, 0x08u);
        const auto k_a0 = MakeGpuSkinGbufBisectKey(0x1000ULL, 0xCCCCULL, 0u, 0u, 900u, 1u, 0u, 0x09u);
        const auto k_off = MakeGpuSkinGbufBisectKey(0x9999ULL, 0xDDDDULL, 0u, 0u, 100u, 1u, 0u, 0x09u);

        std::vector<GpuSkinGbufBisectKey> frozen = {k_b1, k_a2, k_a0, k_a2};
        std::sort(frozen.begin(), frozen.end(), GpuSkinGbufBisectKeyLess);
        frozen.erase(std::unique(frozen.begin(), frozen.end()), frozen.end());
        assert(frozen.size() == 3u);
        // Sorted by model_ins_ptr then mesh_idx: k_a0 (#1), k_a2 (#2), k_b1 (#3).
        assert(FindGpuSkinGbufBisectOrdinal(frozen, k_a0) == 1u);
        assert(FindGpuSkinGbufBisectOrdinal(frozen, k_a2) == 2u);
        assert(FindGpuSkinGbufBisectOrdinal(frozen, k_b1) == 3u);
        assert(FindGpuSkinGbufBisectOrdinal(frozen, k_off) == 0u);

        const u32 total = static_cast<u32>(frozen.size());
        // Range disabled (0..0 or max < min) -> never skips.
        assert(!ShouldSkipGpuSkinGbufBisectOrdinal(1u, total, 0, 0));
        assert(!ShouldSkipGpuSkinGbufBisectOrdinal(2u, total, 3, 1));
        assert(!ShouldSkipGpuSkinGbufBisectOrdinal(0u, total, 1, 3));
        // Slice [2..3] -> skips #2 and #3, keeps #1.
        assert(!ShouldSkipGpuSkinGbufBisectOrdinal(1u, total, 2, 3));
        assert(ShouldSkipGpuSkinGbufBisectOrdinal(2u, total, 2, 3));
        assert(ShouldSkipGpuSkinGbufBisectOrdinal(3u, total, 2, 3));
        // Single item [2..2] and out-of-bounds clamp [2..99].
        assert(ShouldSkipGpuSkinGbufBisectOrdinal(2u, total, 2, 2));
        assert(!ShouldSkipGpuSkinGbufBisectOrdinal(3u, total, 2, 2));
        assert(ShouldSkipGpuSkinGbufBisectOrdinal(3u, total, 2, 99));
    }

    // 3. Bypass Character Blood (`dbg_bypass_paint_tex`) zeroes `blood_amount` and sets no-op pair.
    {
        GpuSkinGbufDrawDesc dd{};
        dd.paint_tex_pair = (7u) | (8u << 16u);
        dd.blood_amount = 0.85f;
        ApplyGpuSkinPaintTexBypass(dd, false);
        assert(dd.paint_tex_pair == ((7u) | (8u << 16u)));
        assert(std::fabs(dd.blood_amount - 0.85f) < 1e-6f);

        ApplyGpuSkinPaintTexBypass(dd, true);
        assert(dd.paint_tex_pair == kGpuSkinPaintNoopPair);
        assert(dd.paint_tex_pair == (1u << 16u));
        assert(dd.blood_amount == 0.0f);
    }

    // 4. Thread-safe global snapshot publish/read round-trip.
    {
        SkinGbufBisectInfo info{};
        info.valid = true;
        info.in_current_frame = true;
        info.total_visible = 12u;
        info.selected_ordinal = 4u;
        info.mat_id = 42u;
        info.paint_alb_slot = 5u;
        info.paint_spec_slot = 6u;
        info.blood_amount = 0.75f;
        VkGpuSkinningPass::PublishSkinGbufBisectInfoGlobal(info);
        const auto got = VkGpuSkinningPass::SnapshotSkinGbufBisectInfoGlobal();
        assert(got.valid && got.total_visible == 12u && got.selected_ordinal == 4u &&
               got.mat_id == 42u && got.paint_alb_slot == 5u && got.paint_spec_slot == 6u);

        SkinGbufBisectRangeSnapshot rng{};
        rng.total_visible = 12u;
        rng.range_min = 4u;
        rng.range_max = 5u;
        rng.draws.push_back(info);
        VkGpuSkinningPass::PublishSkinGbufBisectRangeGlobal(std::move(rng));
        const auto got_rng = VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal();
        assert(got_rng.total_visible == 12u && got_rng.range_min == 4u &&
               got_rng.range_max == 5u && got_rng.draws.size() == 1u);

        VkGpuSkinningPass::PublishSkinGbufBisectInfoGlobal(SkinGbufBisectInfo{});
        VkGpuSkinningPass::PublishSkinGbufBisectRangeGlobal(SkinGbufBisectRangeSnapshot{});
    }

    std::printf(
        "[test_gpu_skinning] 9. Unified Draw & MDI Bisector + PaintTex Bypass PASS\n");
}

static void TestForceLegacyComputeSkipAndNativeAoProxyPolicy() {
    // 1. Master Force Legacy (`dbg_gpu_skinning_force_legacy`) gates Shadow + G-Buffer + Velocity
    //    together and lets `ExecuteCompute` skip `gpu_skinning.comp` cleanly (0.00 ms GPU), while
    //    preserving in-flight snapshots and `BB_GPU_SKINNING=2` Audit mode.
    static_assert(IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Active, GpuSkinGbufMode::Active,
                                                false, false));
    static_assert(!IsGpuSkinGbufMdiSkipEffective(GpuSkinningMode::Active, GpuSkinGbufMode::Active,
                                                 false, true));
    static_assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Active, true, true, false, false));
    static_assert(!IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Active, true, true, false, true));

    static_assert(ShouldSkipGpuSkinningCompute(GpuSkinningMode::Off, false, false, false, false));
    static_assert(!ShouldSkipGpuSkinningCompute(GpuSkinningMode::Audit, true, false, false, false));
    static_assert(!ShouldSkipGpuSkinningCompute(GpuSkinningMode::Active, false, false, false, false));
    static_assert(ShouldSkipGpuSkinningCompute(GpuSkinningMode::Active, true, false, false, false));
    // In-flight snapshot from before toggle still runs compute to avoid 1-frame draw drops.
    static_assert(!ShouldSkipGpuSkinningCompute(GpuSkinningMode::Active, true, false, false, true));
    // If any consumer remained active, compute must not skip.
    static_assert(!ShouldSkipGpuSkinningCompute(GpuSkinningMode::Active, true, true, false, false));
    static_assert(!ShouldSkipGpuSkinningCompute(GpuSkinningMode::Active, true, false, true, false));

    // 2. NativeAo proxy-resolution policy (`854x480` DLSS proxy regardless of `depth_is_proxy`).
    static_assert(NativeAo::ShouldUseProxyTarget(true, true, 0u, true, 854u, 480u));
    static_assert(NativeAo::ShouldUseProxyTarget(true, true, 0u, true, 1280u, 720u));
    static_assert(!NativeAo::ShouldUseProxyTarget(false, true, 0u, true, 2560u, 1440u));
    static_assert(!NativeAo::ShouldUseProxyTarget(true, false, 0u, true, 854u, 480u));
    static_assert(!NativeAo::ShouldUseProxyTarget(true, true, 1u, true, 854u, 480u));
    static_assert(!NativeAo::ShouldUseProxyTarget(true, true, 0u, false, 854u, 480u));
    static_assert(!NativeAo::ShouldUseProxyTarget(true, true, 0u, true, 16u, 16u));

    // 3. Resolution- & mode-aware `MakeGpuProfilerResKey`: distinct across SSR v2 vs PostFX
    //    (formerly colliding on 0x9A71FE10..12) and across live resolution/quality switches.
    const std::array<u64, 12> keys = {
        MakeGpuProfilerResKey(0x9A715510ULL, 427u, 240u, 6u),  // SSR HiZ+SPD 427x240
        MakeGpuProfilerResKey(0x9A715510ULL, 1280u, 720u, 7u), // SSR HiZ+SPD 1280x720
        MakeGpuProfilerResKey(0x9A715511ULL, 427u, 240u, 0u),  // SSR Trace Standard
        MakeGpuProfilerResKey(0x9A715511ULL, 854u, 480u, 1u),  // SSR Trace Ultra
        MakeGpuProfilerResKey(0x9A715512ULL, 427u, 240u, 0u),  // SSR Resolve Standard
        MakeGpuProfilerResKey(0x9A71FE10ULL, 2560u, 1440u),    // PostFX MotionBlur 1440p
        MakeGpuProfilerResKey(0x9A71FE11ULL, 2560u, 1440u),    // PostFX DoF 1440p
        MakeGpuProfilerResKey(0x9A71FE12ULL, 2560u, 1440u),    // PostFX Bloom+AutoExp 1440p
        MakeGpuProfilerResKey(0x9A71A000ULL, 854u, 480u, 1u),  // NativeAo VBAO 480p
        MakeGpuProfilerResKey(0x9A71A000ULL, 2560u, 1440u, 1u),// NativeAo VBAO 1440p
        MakeGpuProfilerResKey(0x9A71A000ULL, 854u, 480u, 2u),  // NativeAo XeGTAO 480p
        MakeGpuProfilerResKey(0x9A71A010ULL, 854u, 480u),      // NativeAo Denoise 480p
    };
    for (std::size_t i = 0u; i < keys.size(); ++i) {
        assert(keys[i] != 0u && keys[i] != 0x5B317ULL);
        for (std::size_t j = i + 1u; j < keys.size(); ++j) {
            assert(keys[i] != keys[j]);
        }
    }

    // 4. Verify all updated GbufMdi & NativeAo SPIR-V binaries pass spirv-val (vulkan1.3).
    const std::array<std::pair<const char*, std::span<const u32>>, 8> extra_shaders{{
        {"gbuf_cull.comp", GBUF_CULL_COMP},
        {"gbuf_mdi_depth.vert", GBUF_MDI_DEPTH_VERT},
        {"gbuf_mdi.vert", GBUF_MDI_VERT},
        {"gbuf_mdi_1l.frag", GBUF_MDI_1L_FRAG},
        {"gbuf_mdi_2l_alb.frag", GBUF_MDI_2L_ALB_FRAG},
        {"gbuf_mdi_2l_full.frag", GBUF_MDI_2L_FULL_FRAG},
        {"gbuf_mdi_cutout_1l.frag", GBUF_MDI_CUTOUT_1L_FRAG},
        {"native_ao_prefilter.comp", NATIVE_AO_PREFILTER_COMP},
    }};
    if (std::system("command -v spirv-val >/dev/null 2>&1") == 0) {
        for (const auto& [name, words] : extra_shaders) {
            assert(!words.empty());
            const std::string spv_path = std::string("/tmp/test_extra_") + name + ".spv";
            {
                std::ofstream f(spv_path, std::ios::binary | std::ios::trunc);
                assert(f.good());
                f.write(reinterpret_cast<const char*>(words.data()),
                        static_cast<std::streamsize>(words.size() * sizeof(u32)));
            }
            const std::string cmd = "spirv-val --target-env vulkan1.3 " + spv_path;
            const int rc = std::system(cmd.c_str());
            std::filesystem::remove(spv_path);
            assert(rc == 0);
        }
    }

    std::printf(
        "[test_gpu_skinning] 10. Force-Legacy Compute Skip + NativeAo Proxy + Profiler Keys + "
        "GbufMdi DepthPrePass SPIR-V PASS\n");
}

static void TestMultiPinBisectors() {
    // 1. CPU 1 GameEngine pinned skip bitset (independent of [skip_min..skip_max]) + VMA index lookup.
    {
        BbGameEngine::ClearPinnedSkips();
        BbGameEngine::SetLiveSkipRange(-1, -1);
        assert(BbGameEngine::GetPinnedSkipCount() == 0u);
        assert(!BbGameEngine::IsPinnedSkip(0));
        assert(!BbGameEngine::IsPinnedSkip(-1));

        // Verify cross-call targets (#168 ModelDraw_FilterAndDispatch, #169 EmitBuckets, #170 LightEnvTable)
        // resolve to valid constant indices for Mode 2 bypass-safe bisection.
        assert(BbGameEngine::FindEntryIndexByVma(0x0224df10ULL) >= 0);
        assert(BbGameEngine::FindEntryIndexByVma(0x0224f120ULL) >= 0);
        assert(BbGameEngine::FindEntryIndexByVma(0x022193d0ULL) >= 0);

        BbGameEngine::TogglePinnedSkip(5);
        BbGameEngine::SetPinnedSkip(120, true);
        BbGameEngine::SetPinnedSkip(168, true);
        assert(BbGameEngine::GetPinnedSkipCount() == 3u);
        assert(BbGameEngine::IsPinnedSkip(5) && BbGameEngine::IsPinnedSkip(120) &&
               BbGameEngine::IsPinnedSkip(168));
        assert(!BbGameEngine::IsPinnedSkip(121));

        // Setting/clearing live skip range does not clobber pinned skips.
        BbGameEngine::SetLiveSkipRange(10, 20);
        assert(BbGameEngine::GetPinnedSkipCount() == 3u);
        BbGameEngine::SetLiveSkipRange(-1, -1);
        assert(BbGameEngine::GetPinnedSkipCount() == 3u);

        BbGameEngine::TogglePinnedSkip(5);
        assert(!BbGameEngine::IsPinnedSkip(5) && BbGameEngine::GetPinnedSkipCount() == 2u);

        BbGameEngine::PinSkipRange(10, 12);
        assert(BbGameEngine::GetPinnedSkipCount() == 5u);
        assert(BbGameEngine::IsPinnedSkip(10) && BbGameEngine::IsPinnedSkip(11) &&
               BbGameEngine::IsPinnedSkip(12));

        BbGameEngine::ClearPinnedSkips();
        assert(BbGameEngine::GetPinnedSkipCount() == 0u);
        assert(!BbGameEngine::IsPinnedSkip(120) && !BbGameEngine::IsPinnedSkip(168));
    }

    // 2. Native Shaders pinned skip bitset + epoch bump + custom-range flag.
    {
        Shader::Backend::SPIRV::ClearPinnedSkips();
        Shader::Backend::SPIRV::SetLiveNativeShaderBisect(true, 0xFFFFFFFFu, 0xFFFFFFFFu);
        assert(Shader::Backend::SPIRV::GetPinnedSkipCount() == 0u);
        const u64 ep0 = Shader::Backend::SPIRV::NativeShaderBisectEpoch();

        Shader::Backend::SPIRV::TogglePinnedSkip(2u);
        assert(Shader::Backend::SPIRV::IsPinnedSkip(2u));
        assert(Shader::Backend::SPIRV::GetPinnedSkipCount() == 1u);
        assert(Shader::Backend::SPIRV::NativeShaderBisectEpoch() == ep0 + 1u);
        assert(Shader::Backend::SPIRV::NativeShadersCustomRange());

        Shader::Backend::SPIRV::PinSkipRange(10u, 13u);
        assert(Shader::Backend::SPIRV::GetPinnedSkipCount() == 5u);
        assert(Shader::Backend::SPIRV::IsPinnedSkip(10u) &&
               Shader::Backend::SPIRV::IsPinnedSkip(13u));
        assert(Shader::Backend::SPIRV::NativeShaderBisectEpoch() == ep0 + 2u);

        Shader::Backend::SPIRV::TogglePinnedSkip(2u);
        assert(!Shader::Backend::SPIRV::IsPinnedSkip(2u));
        assert(Shader::Backend::SPIRV::GetPinnedSkipCount() == 4u);

        Shader::Backend::SPIRV::ClearPinnedSkips();
        assert(Shader::Backend::SPIRV::GetPinnedSkipCount() == 0u);
        assert(!Shader::Backend::SPIRV::IsPinnedSkip(10u));
    }

    // 3. Legacy DrawBisect multi-pin matching, dedup, unpin & cap-64.
    {
        BbDrawBisect::ClearPinnedDraws();
        assert(BbDrawBisect::GetPinnedDrawCount() == 0u);
        const BbDrawBisect::PinnedDrawKey k1{.vs = 0x1111ULL, .ps = 0xAAAAULL, .idx_cnt = 360u, .orig_ordinal = 10u};
        const BbDrawBisect::PinnedDrawKey k2{.vs = 0x2222ULL, .ps = 0xBBBBULL, .idx_cnt = 720u, .orig_ordinal = 25u};
        assert(BbDrawBisect::PinDrawKey(k1));
        assert(!BbDrawBisect::PinDrawKey(k1)); // duplicate rejected
        assert(BbDrawBisect::PinDrawKey(k2));
        assert(BbDrawBisect::GetPinnedDrawCount() == 2u);
        const auto snap = BbDrawBisect::SnapshotPinnedDraws();
        assert(BbDrawBisect::IsPinnedDrawKeyMatched(snap.data(), snap.size(), 0x1111ULL, 0xAAAAULL, 360u));
        assert(BbDrawBisect::IsPinnedDrawKeyMatched(snap.data(), snap.size(), 0x2222ULL, 0xBBBBULL, 720u));
        assert(!BbDrawBisect::IsPinnedDrawKeyMatched(snap.data(), snap.size(), 0x1111ULL, 0xAAAAULL, 361u));
        assert(BbDrawBisect::UnpinDrawKey(0x1111ULL, 0xAAAAULL, 360u));
        assert(BbDrawBisect::GetPinnedDrawCount() == 1u);
        BbDrawBisect::ClearPinnedDraws();
        assert(BbDrawBisect::GetPinnedDrawCount() == 0u);
    }

    // 4. Static G-Buffer MDI multi-pin matching `(inst_id, mesh_id)`.
    {
        StaticMeshRegistry::ClearGbufMdiPinsGlobal();
        assert(StaticMeshRegistry::GetGbufMdiPinCountGlobal() == 0u);
        assert(StaticMeshRegistry::PinGbufMdiDrawGlobal({42u, 7u, 3u, 11u}));
        assert(!StaticMeshRegistry::PinGbufMdiDrawGlobal({42u, 7u, 3u, 11u}));
        assert(StaticMeshRegistry::PinGbufMdiDrawGlobal({99u, 15u, 8u, 30u}));
        assert(StaticMeshRegistry::GetGbufMdiPinCountGlobal() == 2u);
        const auto snap = StaticMeshRegistry::SnapshotGbufMdiPinsGlobal();
        assert(IsGbufMdiKeyPinned(snap.data(), snap.size(), 42u, 7u));
        assert(IsGbufMdiKeyPinned(snap.data(), snap.size(), 99u, 15u));
        assert(!IsGbufMdiKeyPinned(snap.data(), snap.size(), 42u, 8u));
        assert(StaticMeshRegistry::UnpinGbufMdiDrawGlobal(42u, 7u));
        assert(StaticMeshRegistry::GetGbufMdiPinCountGlobal() == 1u);
        StaticMeshRegistry::ClearGbufMdiPinsGlobal();
        assert(StaticMeshRegistry::GetGbufMdiPinCountGlobal() == 0u);
    }

    // 5. Skinned G-Buffer MDI multi-pin matching `GpuSkinGbufBisectKey`.
    {
        VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
        assert(VkGpuSkinningPass::GetSkinGbufPinCountGlobal() == 0u);
        const auto sk1 = MakeGpuSkinGbufBisectKey(0x1000ULL, 0xAAAAULL, 1u, 0u, 300u, 1u, 0u, 0x09u);
        const auto sk2 = MakeGpuSkinGbufBisectKey(0x2000ULL, 0xBBBBULL, 3u, 60u, 900u, 2u, 1u, 0x08u);
        assert(VkGpuSkinningPass::PinSkinGbufDrawGlobal({sk1, 4u}));
        assert(!VkGpuSkinningPass::PinSkinGbufDrawGlobal({sk1, 4u}));
        assert(VkGpuSkinningPass::PinSkinGbufDrawGlobal({sk2, 12u}));
        assert(VkGpuSkinningPass::GetSkinGbufPinCountGlobal() == 2u);
        const auto snap = VkGpuSkinningPass::SnapshotSkinGbufPinsGlobal();
        assert(IsGpuSkinGbufKeyPinned(snap.data(), snap.size(), sk1));
        assert(IsGpuSkinGbufKeyPinned(snap.data(), snap.size(), sk2));
        assert(!IsGpuSkinGbufKeyPinned(
            snap.data(), snap.size(),
            MakeGpuSkinGbufBisectKey(0x3000ULL, 0xCCCCULL, 0u, 0u, 100u, 1u, 0u, 0x09u)));
        assert(VkGpuSkinningPass::UnpinSkinGbufDrawGlobal(sk1));
        assert(VkGpuSkinningPass::GetSkinGbufPinCountGlobal() == 1u);
        VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
        assert(VkGpuSkinningPass::GetSkinGbufPinCountGlobal() == 0u);
    }

    std::printf(
        "[test_gpu_skinning] 11. Multi-Pin Bisectors (GameEngine + NativeShaders + Draw/StaticMDI/SkinMDI) PASS\n");
}

static void TestSamplerLodBiasNoLeakPolicy() {
    using namespace Vulkan::SamplerLodBiasPolicy;

    // 1. SamplerResource layout preservation & no_lod_bias merging without shifting bindings.
    static_assert(sizeof(Shader::SamplerResource) == 36);

    Shader::SamplerResourceList samplers;
    Shader::SharpFetch<Gcn::Sampler> fetch0{};
    fetch0.offsets = {4u, 5u, 6u, 7u};
    fetch0.load_mask = 0x0Fu;

    Shader::SharpFetch<Gcn::Sampler> fetch1{};
    fetch1.offsets = {8u, 9u, 10u, 11u};
    fetch1.load_mask = 0x0Fu;

    // Plain color sample first, then explicit-LOD / cubemap sample on the SAME S#:
    // must reuse binding 0 (zero descriptor binding shift), merge no_lod_bias = true,
    // AND keep IsPureCubeClamp() == false because it is shared with a non-cube 2D texture.
    const u32 b0 = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch0,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = false,
                                          .cube_clamp_edge = false,
                                          .used_non_cube = true});
    assert(b0 == 0u && samplers.size() == 1u && !samplers[0].no_lod_bias &&
           !samplers[0].IsPureCubeClamp());

    const u32 b0_merged = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch0,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = true,
                                          .cube_clamp_edge = true,
                                          .used_non_cube = false});
    assert(b0_merged == 0u && samplers.size() == 1u && samplers[0].no_lod_bias &&
           !samplers[0].IsPureCubeClamp());

    // Reverse order on S# 1: pure cubemap first, then plain 2D sample -> binding 1 stays
    // no_lod_bias == true, while IsPureCubeClamp() transitions true -> false on 2D merge.
    const u32 b1 = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch1,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = true,
                                          .cube_clamp_edge = true,
                                          .used_non_cube = false});
    assert(b1 == 1u && samplers[1].IsPureCubeClamp());
    const u32 b1_plain = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch1,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = false,
                                          .cube_clamp_edge = false,
                                          .used_non_cube = true});
    assert(b1 == 1u && b1_plain == 1u && samplers.size() == 2u && samplers[1].no_lod_bias &&
           !samplers[1].IsPureCubeClamp());

    // Depth compare sampler on fetch0 must still allocate a separate binding.
    const u32 b2_depth = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch0,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = true,
                                          .no_lod_bias = false});
    assert(b2_depth == 2u && samplers.size() == 3u && samplers[2].is_depth &&
           !samplers[2].no_lod_bias && !samplers[2].IsPureCubeClamp());

    // Distinct plain color sampler keeps no_lod_bias == false.
    Shader::SharpFetch<Gcn::Sampler> fetch2{};
    fetch2.offsets = {12u, 13u, 14u, 15u};
    fetch2.load_mask = 0x0Fu;
    const u32 b3_color = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch2,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = false,
                                          .cube_clamp_edge = false,
                                          .used_non_cube = true});
    assert(b3_color == 3u && samplers.size() == 4u && !samplers[3].no_lod_bias &&
           !samplers[3].IsPureCubeClamp());

    // Pure cubemap sampler sampled twice (e.g. Env0 + Env1 on `b9bb200e` S#2) stays pure.
    Shader::SharpFetch<Gcn::Sampler> fetch3{};
    fetch3.offsets = {16u, 17u, 18u, 19u};
    fetch3.load_mask = 0x0Fu;
    const u32 b4_cube0 = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch3,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = true,
                                          .cube_clamp_edge = true,
                                          .used_non_cube = false});
    const u32 b4_cube1 = Shader::AddOrMergeSamplerResource(
        samplers, Shader::SamplerResource{.sharp_fetch = fetch3,
                                          .post_op = Shader::SharpFetchPostOp::None,
                                          .post_op_tsharp_dw3_off = Shader::UNKNOWN_LOCATION,
                                          .is_depth = false,
                                          .no_lod_bias = true,
                                          .cube_clamp_edge = true,
                                          .used_non_cube = false});
    assert(b4_cube0 == 4u && b4_cube1 == 4u && samplers.size() == 5u && samplers[4].no_lod_bias &&
           samplers[4].IsPureCubeClamp());

    // 2. Stage-B & MT variant selection + EffectiveLodBias + ApplyCubeClampToEdge invariants.
    static_assert(SelectStageBVariant(false, false, false) == kStageBVariantGfxColor);
    static_assert(SelectStageBVariant(false, true, false) == kStageBVariantCsColor);
    static_assert(SelectStageBVariant(false, true, true) == kStageBVariantCsColor);
    static_assert(SelectStageBVariant(false, true, true, true) == kStageBVariantCsColor);
    static_assert(SelectStageBVariant(true, false, false) == kStageBVariantDepth);
    static_assert(SelectStageBVariant(true, false, true) == kStageBVariantDepth);
    static_assert(SelectStageBVariant(true, false, true, true) == kStageBVariantDepth);
    static_assert(SelectStageBVariant(true, true, true) == kStageBVariantDepth);
    static_assert(SelectStageBVariant(false, false, true) == kStageBVariantGfxColorUnbiased);
    static_assert(SelectStageBVariant(false, false, true, true) == kStageBVariantGfxCubeClamp);
    static_assert(SelectStageBVariant(false, false, false, true) == kStageBVariantGfxCubeClamp);

    static_assert(StageBVariantUsesLodBias(kStageBVariantGfxColor));
    static_assert(StageBVariantUsesLodBias(kStageBVariantCsColor));
    static_assert(!StageBVariantUsesLodBias(kStageBVariantDepth));
    static_assert(!StageBVariantUsesLodBias(kStageBVariantGfxColorUnbiased));
    static_assert(!StageBVariantUsesLodBias(kStageBVariantGfxCubeClamp));
    static_assert(!StageBVariantUsesCubeClamp(kStageBVariantGfxColor));
    static_assert(!StageBVariantUsesCubeClamp(kStageBVariantCsColor));
    static_assert(!StageBVariantUsesCubeClamp(kStageBVariantDepth));
    static_assert(!StageBVariantUsesCubeClamp(kStageBVariantGfxColorUnbiased));
    static_assert(StageBVariantUsesCubeClamp(kStageBVariantGfxCubeClamp));

    static_assert(SelectMtSlot(false, false) == kMtSlotGfxColor);
    static_assert(SelectMtSlot(true, false) == kMtSlotDepth);
    static_assert(SelectMtSlot(true, true) == kMtSlotDepth);
    static_assert(SelectMtSlot(true, true, true) == kMtSlotDepth);
    static_assert(SelectMtSlot(false, true) == kMtSlotGfxColorUnbiased);
    static_assert(SelectMtSlot(false, true, true) == kMtSlotGfxCubeClamp);
    static_assert(SelectMtSlot(false, false, true) == kMtSlotGfxCubeClamp);
    static_assert(!MtSlotUsesCubeClamp(kMtSlotGfxColor));
    static_assert(!MtSlotUsesCubeClamp(kMtSlotDepth));
    static_assert(!MtSlotUsesCubeClamp(kMtSlotGfxColorUnbiased));
    static_assert(MtSlotUsesCubeClamp(kMtSlotGfxCubeClamp));

    assert(EffectiveLodBias(-1.58f, false, false) == -1.58f);
    assert(EffectiveLodBias(-1.58f, true, false) == 0.0f);
    assert(EffectiveLodBias(-1.58f, false, true) == 0.0f);
    assert(EffectiveLodBias(-2.58f, false, true) == 0.0f);
    assert(EffectiveLodBias(-1.58f, false, false, true) == 0.0f);

    Gcn::Sampler wrap_s{};
    wrap_s.clamp_x = Gcn::ClampMode::Wrap;
    wrap_s.clamp_y = Gcn::ClampMode::Wrap;
    wrap_s.clamp_z = Gcn::ClampMode::Mirror;
    ApplyCubeClampToEdge(wrap_s, false);
    assert(wrap_s.clamp_x == Gcn::ClampMode::Wrap && wrap_s.clamp_y == Gcn::ClampMode::Wrap &&
           wrap_s.clamp_z == Gcn::ClampMode::Mirror);
    ApplyCubeClampToEdge(wrap_s, true);
    assert(wrap_s.clamp_x == Gcn::ClampMode::ClampLastTexel &&
           wrap_s.clamp_y == Gcn::ClampMode::ClampLastTexel &&
           wrap_s.clamp_z == Gcn::ClampMode::Mirror);

    // 3. Stage-B 5-variant cache isolation for same S# uid across bias changes (zero thrashing).
    struct SimStageBSlot {
        u32 bias_bits = 0u;
        std::array<u64, kStageBVariantCount> ticks{~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL};
        std::array<u64, kStageBVariantCount> handles{};
    } slot;
    constexpr u64 kGen = 1u;
    const u32 bias_perf = std::bit_cast<u32>(-1.58f);
    const u32 bias_zero = std::bit_cast<u32>(0.0f);

    // Populate biased color [0], depth [2], unbiased [3], and cube-clamp [4] on the same S# uid.
    slot.bias_bits = bias_perf;
    slot.handles[kStageBVariantGfxColor] = 0x1001u;
    slot.ticks[kStageBVariantGfxColor] = kGen;
    slot.handles[kStageBVariantDepth] = 0x1002u;
    slot.ticks[kStageBVariantDepth] = kGen;
    slot.handles[kStageBVariantGfxColorUnbiased] = 0x1003u;
    slot.ticks[kStageBVariantGfxColorUnbiased] = kGen;
    slot.handles[kStageBVariantGfxCubeClamp] = 0x1004u;
    slot.ticks[kStageBVariantGfxCubeClamp] = kGen;

    auto is_hit = [&](u32 variant, u32 cur_bias_bits) -> bool {
        return slot.handles[variant] != 0u && slot.ticks[variant] == kGen &&
               (!StageBVariantUsesLodBias(variant) || slot.bias_bits == cur_bias_bits);
    };

    // Unbiased [3], depth [2], and cube-clamp [4] hit under ANY draw bias without invalidating [0].
    assert(is_hit(kStageBVariantGfxColor, bias_perf));
    assert(is_hit(kStageBVariantGfxColorUnbiased, bias_perf));
    assert(is_hit(kStageBVariantGfxColorUnbiased, bias_zero));
    assert(is_hit(kStageBVariantGfxCubeClamp, bias_perf));
    assert(is_hit(kStageBVariantGfxCubeClamp, bias_zero));
    assert(is_hit(kStageBVariantDepth, bias_zero));

    // When a biased draw switches bias (-1.58f -> 0.0f), only [0]/[1] invalidate; [2]/[3]/[4] survive.
    assert(!is_hit(kStageBVariantGfxColor, bias_zero));
    slot.bias_bits = bias_zero;
    slot.handles[kStageBVariantGfxColor] = 0u;
    slot.handles[kStageBVariantCsColor] = 0u;
    slot.ticks[kStageBVariantGfxColor] = ~0ULL;
    slot.ticks[kStageBVariantCsColor] = ~0ULL;
    assert(is_hit(kStageBVariantDepth, bias_perf));
    assert(is_hit(kStageBVariantGfxColorUnbiased, bias_perf));
    assert(is_hit(kStageBVariantGfxCubeClamp, bias_perf));
    assert(slot.handles[kStageBVariantGfxColorUnbiased] == 0x1003u);
    assert(slot.handles[kStageBVariantGfxCubeClamp] == 0x1004u);

    std::printf(
        "[test_gpu_skinning] 12. SamplerResource no_lod_bias, Pure-Cube Clamp & Stage-B/MT Cache Isolation PASS\n");
}

static void TestBbAvPlayerMovieAudioReadyWait() {
    using namespace BbAvPlayer;

    alignas(16) BbMoviePlayerLayout mp{};
    int fake_handle_obj = 0;
    void* const handle = &fake_handle_obj;
    int other_handle_obj = 0;
    void* const other_handle = &other_handle_obj;

    // 1. Signature validation (object_ptr +0x98 == handle, +0x2dd == 1).
    assert(!MatchesBbMoviePlayerSignature(nullptr, handle));
    assert(!MatchesBbMoviePlayerSignature(&mp, nullptr));
    assert(!MatchesBbMoviePlayerSignature(&mp, handle));
    mp.av_handle = handle;
    assert(!MatchesBbMoviePlayerSignature(&mp, handle));
    mp.initialized_flag = 1u;
    assert(MatchesBbMoviePlayerSignature(&mp, handle));
    assert(!MatchesBbMoviePlayerSignature(&mp, other_handle));

    // 2. Immediate wakeup when MoviePlayer::StartMovie & MvAudioPlayRunnable::Run are ready.
    mp.movie_state = 1u;
    mp.audio_runnable.av_handle = handle;
    mp.audio_runnable.state1 = kMovieAudioStateRunning;
    std::stop_source ss_ok;
    const auto imm = WaitForMoviePlayerAudioReady(
        &mp, handle, ss_ok.get_token(), [] { return false; }, 200u, 40u, 2u);
    assert(imm.status == MovieAudioWaitStatus::Ready);
    assert(imm.waited_ms < 20u);
    assert(imm.last_movie_state == 1u && imm.last_audio_state1 == 2u);

    // 3. Deterministic async wait: StartMovie transitions 0 -> 1 -> audio thread sets state1 = 2 ->
    //    StartMovie finishes movie_state = 1. Must NOT return early on state1==1 or movie_state==0.
    mp.movie_state = 0u;
    mp.audio_runnable.av_handle = nullptr;
    mp.audio_runnable.state1 = 0u;
    std::thread audio_sim([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        __atomic_store_n(&mp.audio_runnable.av_handle, handle, __ATOMIC_RELEASE);
        __atomic_store_n(&mp.audio_runnable.state1, 1u, __ATOMIC_RELEASE);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        __atomic_store_n(&mp.audio_runnable.state1, kMovieAudioStateRunning, __ATOMIC_RELEASE);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        __atomic_store_n(&mp.movie_state, 1u, __ATOMIC_RELEASE);
    });
    const auto async_res = WaitForMoviePlayerAudioReady(
        &mp, handle, ss_ok.get_token(), [] { return false; }, 300u, 40u, 2u);
    audio_sim.join();
    assert(async_res.status == MovieAudioWaitStatus::Ready);
    assert(async_res.waited_ms >= 25u && async_res.waited_ms < 250u);
    assert(async_res.last_movie_state == 1u && async_res.last_audio_state1 == 2u);

    // 4. Bounded timeout when Mv_AudioPlayThread never reaches state1 == 2.
    mp.audio_runnable.state1 = 1u;
    const auto to_res = WaitForMoviePlayerAudioReady(
        &mp, handle, ss_ok.get_token(), [] { return false; }, 20u, 40u, 2u);
    assert(to_res.status == MovieAudioWaitStatus::TimedOut);
    assert(to_res.waited_ms >= 18u);
    assert(to_res.last_audio_state1 == 1u);

    // 5. Immediate abort on stop_token or state-change predicate.
    std::stop_source ss_abort;
    ss_abort.request_stop();
    const auto ab_tok = WaitForMoviePlayerAudioReady(
        &mp, handle, ss_abort.get_token(), [] { return false; }, 300u, 40u, 2u);
    assert(ab_tok.status == MovieAudioWaitStatus::Aborted && ab_tok.waited_ms < 20u);

    const auto ab_pred = WaitForMoviePlayerAudioReady(
        &mp, handle, ss_ok.get_token(), [] { return true; }, 300u, 40u, 2u);
    assert(ab_pred.status == MovieAudioWaitStatus::Aborted && ab_pred.waited_ms < 20u);

    // 6. Non-matching caller falls back to bounded interruptible wait.
    const auto fb = WaitForMoviePlayerAudioReady(
        &mp, other_handle, ss_ok.get_token(), [] { return false; }, 300u, 12u, 2u);
    assert(fb.status == MovieAudioWaitStatus::FallbackComplete && fb.waited_ms >= 10u);

    std::printf(
        "[test_gpu_skinning] 13. BbAvPlayer MoviePlayer Audio-Thread Ready Wait PASS\n");
}

int main() {
    TestEnvVramAndAbi();
    TestSlotAllocatorAndSeqRing();
    TestPerSubmeshXpbdClothFilter();
    TestSpirvVal();
    TestVulkanComputeSkinning();
    TestStep32B1GbufContractsAndAudit();
    TestStep32B2ActiveSkinGbufMdi();
    TestStep32CSkinnedShadowCutout();
    TestStep32EMaterialRetirementTombstone();
    TestUnifiedDrawAndSkinGbufBisector();
    TestForceLegacyComputeSkipAndNativeAoProxyPolicy();
    TestMultiPinBisectors();
    TestSamplerLodBiasNoLeakPolicy();
    TestBbAvPlayerMovieAudioReadyWait();
    std::printf("[test_gpu_skinning] ALL TESTS PASSED!\n");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Unit tests for GpuStaticMeshRegistry data contract, Hot/Cold SoA layouts, single-LOD
// EntityLiveState packing, mixed-entity classification, and gpu_timeline-gated IndexArenaAllocator.

#include <cassert>
#include <cmath>
#include <cstdio>

#include "render/static_mesh_registry_types.h"

namespace {

void TestStructLayouts() {
    static_assert(sizeof(Vulkan::GpuStaticMeshHot) == 64u);
    static_assert(sizeof(Vulkan::GpuStaticMeshCold) == 64u);
    static_assert(sizeof(Vulkan::GpuStaticInstance) == 128u);
    static_assert(sizeof(Vulkan::GpuDrawGroupEntry) == 32u);
    static_assert(sizeof(Vulkan::GpuShadowCullView) == 208u);
    static_assert(sizeof(Vulkan::ShadowMdiViewSubmit) == 304u);
    static_assert(sizeof(Vulkan::GpuIndirectDrawCmd) == 20u);

    assert(Vulkan::ComputeShadowMdiBucket(false, false) == 0u);
    assert(Vulkan::ComputeShadowMdiBucket(false, true) == 1u);
    assert(Vulkan::ComputeShadowMdiBucket(true, false) == 2u);
    assert(Vulkan::ComputeShadowMdiBucket(true, true) == 3u);
}

void TestEntityClassification() {
    assert(Vulkan::ClassifyStaticEntity(0u, 0u) == Vulkan::StaticEntityClass::Fallback);
    assert(Vulkan::ClassifyStaticEntity(0u, 3u) == Vulkan::StaticEntityClass::Fallback);
    assert(Vulkan::ClassifyStaticEntity(4u, 0u) == Vulkan::StaticEntityClass::PureOpaqueMdi);
    assert(Vulkan::ClassifyStaticEntity(4u, 1u) == Vulkan::StaticEntityClass::MixedMdi);
}

void TestSingleLodAndLiveState() {
    // Model has LOD0 (bit 0) and LOD2 (bit 2), missing LOD1 (bit 1):
    constexpr uint32_t kMask = (1u << 0u) | (1u << 2u);
    assert(Vulkan::ResolveModelLod(0u, kMask) == 0u);
    assert(Vulkan::ResolveModelLod(1u, kMask) == 0u); // Falls back to highest lower present bit
    assert(Vulkan::ResolveModelLod(2u, kMask) == 2u);
    assert(Vulkan::ResolveModelLod(5u, kMask) == 2u); // Clamped to 2

    // Only LOD0 present:
    assert(Vulkan::ResolveModelLod(2u, 1u) == 0u);

    const uint32_t active_lod1 = Vulkan::PackEntityLiveState(true, 1u, 42u);
    assert(Vulkan::UnpackEntityActive(active_lod1));
    assert(Vulkan::UnpackEntityLod(active_lod1) == 1u);
    assert((active_lod1 >> 8u) == 42u);

    // 0-frame disable when rigid <Obj breaks or moves:
    const uint32_t disabled = Vulkan::PackEntityLiveState(false, 1u, 42u);
    assert(!Vulkan::UnpackEntityActive(disabled));
    assert(Vulkan::UnpackEntityLod(disabled) == 1u);
}

void TestIndexArenaGpuTimelineReclaimAndCoalesce() {
    Vulkan::IndexArenaAllocator arena(1024u);
    assert(arena.Capacity() == 1024u);
    assert(arena.FreeIndices() == 1024u);
    assert(arena.FreeBlockCount() == 1u);

    auto a = arena.Allocate(300u, 4u);
    auto b = arena.Allocate(300u, 4u);
    auto c = arena.Allocate(400u, 4u);
    assert(a && b && c);
    assert(a.first_index == 0u && a.count == 300u);
    assert(b.first_index == 300u && b.count == 300u);
    assert(c.first_index == 600u && c.count == 400u);
    assert(arena.UsedIndices() == 1000u);
    assert(arena.FreeIndices() == 24u);

    // Exhausted allocation returns empty without corrupting state.
    auto fail = arena.Allocate(64u, 4u);
    assert(!fail);

    // Defer free of `a` at tick 10 and `b` at tick 12: neither may be reused before GPU tick passes!
    arena.DeferFree(a.first_index, a.count, 10u);
    arena.DeferFree(b.first_index, b.count, 12u);
    assert(arena.UsedIndices() == 400u);
    assert(arena.QuarantinedIndices() == 600u);
    assert(arena.FreeIndices() == 24u);

    // Tick 9 completed -> 0 slices reclaimed.
    assert(arena.Reclaim([](uint64_t t) { return t <= 9u; }) == 0u);
    assert(!arena.Allocate(300u, 4u));

    // Tick 10 completed -> only `a` (300) reclaimed; `b` (tick 12) stays quarantined!
    assert(arena.Reclaim([](uint64_t t) { return t <= 10u; }) == 1u);
    assert(arena.QuarantinedIndices() == 300u);
    assert(arena.FreeIndices() == 324u);
    assert(!arena.Allocate(500u, 4u)); // Cannot coalesce with quarantined `b` yet!

    // Tick 12 completed -> `b` reclaimed AND coalesced with `a` into one contiguous 600-index block!
    assert(arena.Reclaim([](uint64_t t) { return t <= 12u; }) == 1u);
    assert(arena.QuarantinedIndices() == 0u);
    assert(arena.FreeIndices() == 624u);
    assert(arena.FreeBlockCount() == 2u); // [0..600) and [1000..1024)

    auto big = arena.Allocate(600u, 4u);
    assert(big && big.first_index == 0u && big.count == 600u);

    // Free everything and verify full single-block coalescing back to 1024.
    arena.DeferFree(big.first_index, big.count, 15u);
    arena.DeferFree(c.first_index, c.count, 15u);
    assert(arena.Reclaim([](uint64_t t) { return t <= 15u; }) == 2u);
    assert(arena.UsedIndices() == 0u);
    assert(arena.QuarantinedIndices() == 0u);
    assert(arena.FreeIndices() == 1024u);
    assert(arena.FreeBlockCount() == 1u);
    assert(arena.TotalReclaimedSlices() == 4u);
}

void TestTransformLocalAabb() {
    // 90-degree Y rotation + translation (10, -5, 20), scale 2 on X.
    const float r0[4] = {0.0f, 0.0f, 1.0f, 10.0f};
    const float r1[4] = {0.0f, 1.0f, 0.0f, -5.0f};
    const float r2[4] = {-2.0f, 0.0f, 0.0f, 20.0f};
    const float lmin[3] = {-1.0f, 0.0f, 2.0f};
    const float lmax[3] = {3.0f, 4.0f, 6.0f};
    float wmin[3]{}, wmax[3]{};
    assert(Vulkan::TransformLocalAabbToWorld(r0, r1, r2, lmin, lmax, wmin, wmax));
    // X_w = z_l + 10 -> [12, 16]
    // Y_w = y_l - 5  -> [-5, -1]
    // Z_w = -2*x_l + 20 -> [14, 22]
    assert(std::fabs(wmin[0] - 12.0f) < 1e-5f && std::fabs(wmax[0] - 16.0f) < 1e-5f);
    assert(std::fabs(wmin[1] - (-5.0f)) < 1e-5f && std::fabs(wmax[1] - (-1.0f)) < 1e-5f);
    assert(std::fabs(wmin[2] - 14.0f) < 1e-5f && std::fabs(wmax[2] - 22.0f) < 1e-5f);

    // Empty local AABB must return false (caller falls back to entity world AABB).
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    assert(!Vulkan::TransformLocalAabbToWorld(r0, r1, r2, zero, zero, wmin, wmax));
}

void TestEnvParsing() {
    assert(Vulkan::ParseShadowMdiModeEnv(nullptr) == Vulkan::ShadowMdiMode::Active);
    assert(Vulkan::ParseShadowMdiModeEnv("") == Vulkan::ShadowMdiMode::Active);
    assert(Vulkan::ParseShadowMdiModeEnv("0") == Vulkan::ShadowMdiMode::Off);
    assert(Vulkan::ParseShadowMdiModeEnv("1") == Vulkan::ShadowMdiMode::Active);
    assert(Vulkan::ParseShadowMdiModeEnv("2") == Vulkan::ShadowMdiMode::DryRunAudit);
}

void TestShadowCullBatchRingDeterministicSealing() {
    Vulkan::ShadowCullBatchRing<128u> ring{};
    std::vector<Vulkan::ShadowMdiViewSubmit> fetched;

    auto make_view = [](uint32_t pass_kind, uint32_t tag) {
        Vulkan::ShadowMdiViewSubmit v{};
        v.pass_kind = pass_kind;
        v.viewport_dim = tag;
        return v;
    };

    // 1. Interleaved CSM (pass_kind=1) and LocalShadow (pass_kind=0) NEVER split each other.
    uint32_t csm_bid0 = 0u, csm_vidx0 = 0u;
    assert(ring.Enqueue(10u, make_view(1u, 1000u), csm_bid0, csm_vidx0));
    assert(csm_bid0 != 0u && csm_vidx0 == 0u);

    uint32_t loc_bid = 0u;
    for (uint32_t f = 0u; f < 6u; ++f) {
        uint32_t bid = 0u, vidx = 0u;
        assert(ring.Enqueue(500u, make_view(0u, 512u + f), bid, vidx));
        if (f == 0u) {
            loc_bid = bid;
        }
        assert(bid == loc_bid && bid != csm_bid0);
        assert(vidx == f);
    }

    uint32_t csm_bid1 = 0u, csm_vidx1 = 0u;
    assert(ring.Enqueue(10u, make_view(1u, 1001u), csm_bid1, csm_vidx1));
    assert(csm_bid1 == csm_bid0 && csm_vidx1 == 1u);

    // Explicitly seal both passes on CPU 1 before CPU 3 fetches.
    assert(ring.SealActiveByKind(1u));
    assert(!ring.SealActiveByKind(1u)); // Idempotent once sealed
    assert(ring.SealActiveByKind(0u));
    assert(!ring.SealActiveByKind(0u));

    assert(ring.TryFetch(csm_bid0, fetched));
    assert(fetched.size() == 2u);
    assert(fetched[0].viewport_dim == 1000u && fetched[0].cull.output_view_idx == 0u);
    assert(fetched[1].viewport_dim == 1001u && fetched[1].cull.output_view_idx == 1u);

    assert(ring.TryFetch(loc_bid, fetched));
    assert(fetched.size() == 6u);
    for (uint32_t f = 0u; f < 6u; ++f) {
        assert(fetched[f].viewport_dim == 512u + f && fetched[f].cull.output_view_idx == f);
    }

    // 2. Explicit `Seal(batch_id)` forces a fresh batch even for the same `(frame_id, pass_kind)`.
    uint32_t b_a = 0u, v_a = 0u;
    assert(ring.Enqueue(77u, make_view(1u, 1u), b_a, v_a));
    assert(ring.Seal(b_a));
    uint32_t b_b = 0u, v_b = 0u;
    assert(ring.Enqueue(77u, make_view(1u, 2u), b_b, v_b));
    assert(b_b != b_a && v_b == 0u);
    assert(ring.Seal(b_b));

    // 3. Partial-frame / mid-frame flush guard: TryFetch on an unsealed batch succeeds immediately
    //    (non-blocking) and seals it so late enqueues open a fresh batch without mutating it.
    uint32_t b_partial = 0u, v_partial = 0u;
    assert(ring.Enqueue(88u, make_view(0u, 10u), b_partial, v_partial));
    assert(ring.TryFetch(b_partial, fetched));
    assert(fetched.size() == 1u && fetched[0].viewport_dim == 10u);

    uint32_t b_late = 0u, v_late = 0u;
    assert(ring.Enqueue(88u, make_view(0u, 11u), b_late, v_late));
    assert(b_late != b_partial && v_late == 0u);
    // Original batch remains immutable with 1 view.
    assert(ring.TryFetch(b_partial, fetched));
    assert(fetched.size() == 1u && fetched[0].viewport_dim == 10u);
    assert(ring.TryFetch(b_late, fetched));
    assert(fetched.size() == 1u && fetched[0].viewport_dim == 11u);

    // 4. Overflow beyond `kMaxCullViewsPerBatch` (12 views) opens a fresh batch cleanly.
    uint32_t ov_first = 0u;
    for (uint32_t i = 0u; i < Vulkan::kMaxCullViewsPerBatch; ++i) {
        uint32_t bid = 0u, vidx = 0u;
        assert(ring.Enqueue(99u, make_view(0u, i), bid, vidx));
        if (i == 0u) ov_first = bid;
        assert(bid == ov_first && vidx == i);
    }
    uint32_t ov_next = 0u, ov_next_vidx = 0u;
    assert(ring.Enqueue(99u, make_view(0u, 99u), ov_next, ov_next_vidx));
    assert(ov_next != ov_first && ov_next_vidx == 0u);
    assert(ring.TryFetch(ov_first, fetched) && fetched.size() == Vulkan::kMaxCullViewsPerBatch);
    assert(ring.TryFetch(ov_next, fetched) && fetched.size() == 1u);

    // 5. Per-frame `entity_live_state` snapshot inside `ShadowCullBatchRing`:
    //    Frame F seals with slot 5 active; Frame F+1 `wantResync` zeroes slot 5 and allocates slot 6.
    //    CPU 3 fetching Frame F MUST see slot 5 active (0 1-frame shadow flicker) and hw == 6.
    std::array<std::atomic<uint32_t>, 8> live_states{};
    for (auto& s : live_states) {
        s.store(0u, std::memory_order_relaxed);
    }
    const uint32_t f_state5 = Vulkan::PackEntityLiveState(true, 0u, 42u);
    live_states[5].store(f_state5, std::memory_order_relaxed);

    uint32_t snap_bid = 0u, snap_vidx = 0u;
    assert(ring.Enqueue(200u, make_view(1u, 2000u), snap_bid, snap_vidx, live_states.data(), 6u));
    assert(ring.SealActiveByKind(1u, live_states.data(), 6u));

    // Simulate Frame F+1 mutating live atomics BEFORE CPU 3 fetches Frame F's shadow batch.
    live_states[5].store(0u, std::memory_order_relaxed);
    live_states[6].store(Vulkan::PackEntityLiveState(true, 0u, 99u), std::memory_order_relaxed);

    std::vector<uint32_t> fetched_states;
    bool states_valid = false;
    assert(ring.TryFetch(snap_bid, fetched, &fetched_states, &states_valid));
    assert(states_valid && fetched_states.size() == 6u);
    assert(fetched_states[5] == f_state5);
}

void TestTightVramCompactPoolProfile() {
    // 6 GB GPU (GTX 1660 SUPER: 5,966 MiB) and 4 GB GPU (GTX 1650: 3,935 MiB) -> compact profile.
    assert(Vulkan::IsTightVramPoolDevice(false, 5966ULL << 20, 5966ULL << 20));
    assert(Vulkan::IsTightVramPoolDevice(false, 3935ULL << 20, 3935ULL << 20));
    assert(Vulkan::IsTightVramPoolDevice(false, Vulkan::kTightVramPoolLimitBytes,
                                         Vulkan::kTightVramPoolLimitBytes));
    // 8 GB+ discrete GPU -> full profile.
    assert(!Vulkan::IsTightVramPoolDevice(false, 8192ULL << 20, 8192ULL << 20));
    assert(!Vulkan::IsTightVramPoolDevice(false, 24576ULL << 20, 24576ULL << 20));
    // Integrated GPU checks total_memory_budget (<= 6.5 GiB vs 8 GiB).
    assert(Vulkan::IsTightVramPoolDevice(true, 0ULL, 6144ULL << 20));
    assert(!Vulkan::IsTightVramPoolDevice(true, 0ULL, 8192ULL << 20));

    const auto compact = Vulkan::ComputeStaticMeshRegistryPoolProfile(true);
    const auto full = Vulkan::ComputeStaticMeshRegistryPoolProfile(false);

    assert(compact.u16_cap_indices == (24u << 20));
    assert(compact.u32_cap_indices == (2u << 20));
    assert(compact.shadow_cull_ring_slots == 16u);
    assert(compact.shadow_max_draws_per_view_bucket == 1024u);
    assert(compact.gbuf_max_draws_per_bucket == 512u);

    assert(full.u16_cap_indices == (48u << 20));
    assert(full.u32_cap_indices == (8u << 20));
    assert(full.shadow_cull_ring_slots == Vulkan::kShadowMdiCullRingSlots);
    assert(full.shadow_max_draws_per_view_bucket == 1536u);
    assert(full.gbuf_max_draws_per_bucket == 1024u);

    // Verify DeviceLocal pool math matches audit (~88.9 MiB compact vs ~228.3 MiB full, saving ~139.4 MiB).
    auto calc_registry_device_local_bytes = [](const Vulkan::StaticMeshRegistryPoolProfile& p) -> uint64_t {
        const uint64_t mega = static_cast<uint64_t>(p.u16_cap_indices) * sizeof(uint16_t) +
                              static_cast<uint64_t>(p.u32_cap_indices) * sizeof(uint32_t);
        const uint64_t ssbos =
            static_cast<uint64_t>(Vulkan::kMaxStaticMeshes) *
                (sizeof(Vulkan::GpuStaticMeshHot) + sizeof(Vulkan::GpuStaticMeshCold)) +
            static_cast<uint64_t>(Vulkan::kMaxStaticInstances) * sizeof(Vulkan::GpuStaticInstance) +
            static_cast<uint64_t>(Vulkan::kMaxStaticDrawGroups) * sizeof(Vulkan::GpuDrawGroupEntry) +
            static_cast<uint64_t>(Vulkan::kMaxStaticMeshEntities) *
                (sizeof(Vulkan::GpuStaticEntityLodDesc) + sizeof(Vulkan::GpuStaticEntityGbufCold));
        const uint64_t shadow_per_slot =
            static_cast<uint64_t>(Vulkan::kMaxCullViewsPerBatch) * Vulkan::kNumShadowMdiBuckets *
                p.shadow_max_draws_per_view_bucket *
                (sizeof(Vulkan::GpuIndirectDrawCmd) + sizeof(uint32_t)) +
            static_cast<uint64_t>(Vulkan::kMaxCullViewsPerBatch) *
                (Vulkan::kNumShadowMdiBuckets + 1u) * sizeof(uint32_t);
        const uint64_t gbuf_per_slot =
            static_cast<uint64_t>(Vulkan::kNumGbufMdiBuckets) * p.gbuf_max_draws_per_bucket *
                (sizeof(Vulkan::GpuIndirectDrawCmd) + sizeof(uint32_t) + 2u * sizeof(uint32_t)) +
            static_cast<uint64_t>(Vulkan::kGbufMdiDrawCountWords) * sizeof(uint32_t) +
            static_cast<uint64_t>(Vulkan::kMaxStaticInstances) * sizeof(uint32_t);
        return mega + ssbos + shadow_per_slot * p.shadow_cull_ring_slots +
               gbuf_per_slot * Vulkan::kGbufMdiCullRingSlots;
    };
    const uint64_t compact_mib = calc_registry_device_local_bytes(compact) >> 20;
    const uint64_t full_mib = calc_registry_device_local_bytes(full) >> 20;
    assert(compact_mib <= 106u);
    assert(full_mib >= 220u);
    assert((full_mib - compact_mib) >= 120u);
}

} // namespace

int main() {
    TestStructLayouts();
    TestEntityClassification();
    TestSingleLodAndLiveState();
    TestIndexArenaGpuTimelineReclaimAndCoalesce();
    TestTransformLocalAabb();
    TestEnvParsing();
    TestShadowCullBatchRingDeterministicSealing();
    TestTightVramCompactPoolProfile();
    std::printf("test_static_mesh_registry: ALL PASS\n");
    return 0;
}

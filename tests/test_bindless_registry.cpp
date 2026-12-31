// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone unit tests for GPU-Driven Tier 2 Bindless Textures & Materials pure contracts:
//   1. BB_GPU_BINDLESS env parser (default Off = 0, Active = 1, DryRunAudit = 2)
//   2. GpuMaterialEntry 128 B ABI layout, equality & deterministic hash
//   3. BindlessSlotAllocator: fallback slots [0..3] protection, exhaustion, gpu_timeline quarantine,
//      out-of-order tick reclamation, double-retire protection
//   4. BindlessSamplerTable: refcounted deduplication, quarantine only on final release, slot reuse
//   5. BindlessMaterialTable: immutable default slot 0, refcounted deduplication, Retire/Reclaim
//      quarantine + slot reuse, PatchTexSlot & PopDirtyBatch coalescing
//   6. BindlessTextureLookupIndex: `(guest_addr, is_srgb)` separation, full-mip priority, multi-view fallback
//   7. BindlessStagingRingTracker: 4-slot ring acquisition, exhaustion guard, IsFree reuse
//   8. BindlessGbufAuditStats: honest per-bucket (incl. Cutout) and fallback-reason accounting

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "render/bindless_registry_types.h"

using namespace Vulkan;

static void TestEnvParser() {
    assert(ParseBindlessModeEnv(nullptr) == BindlessMode::Off);
    assert(ParseBindlessModeEnv("") == BindlessMode::Off);
    assert(ParseBindlessModeEnv("0") == BindlessMode::Off);
    assert(ParseBindlessModeEnv("1") == BindlessMode::Active);
    assert(ParseBindlessModeEnv("2") == BindlessMode::DryRunAudit);
    assert(ParseBindlessModeEnv("99") == BindlessMode::Off);
}

static void TestMaterialEntryLayoutAndHash() {
    static_assert(sizeof(GpuMaterialEntry) == 128u);
    static_assert(alignof(GpuMaterialEntry) == 16u);
    static_assert(kBindlessDescriptorSetIndex == 2u);

    const GpuMaterialEntry a = MakeDefaultGpuMaterialEntry();
    const GpuMaterialEntry b = MakeDefaultGpuMaterialEntry();
    assert(a == b);
    assert(a.Hash() == b.Hash());
    assert(a.tex_slots[kMatTexDiffuse0] == kBindlessTexFallbackWhite);
    assert(a.tex_slots[kMatTexNormal0] == kBindlessTexFallbackFlatNormal);
    assert(a.tex_slots[kMatTexBlendMask] == kBindlessTexFallbackBlack);
    assert(a.tex_slots[kMatTexSpec0] == kBindlessTexFallbackDefaultRoughSpec);

    GpuMaterialEntry c = a;
    c.tex_slots[kMatTexDiffuse0] = 42u;
    assert(!(a == c));
    assert(a.Hash() != c.Hash());

    GpuMaterialEntry d = a;
    d.albedo_scale[0] = 0.75f;
    assert(!(a == d));
    assert(a.Hash() != d.Hash());
}

static void TestSlotAllocatorQuarantineAndFallbackProtection() {
    BindlessSlotAllocator alloc(8u, kBindlessReservedTextureSlots);
    assert(alloc.Capacity() == 8u);
    assert(alloc.ReservedSlots() == 4u);
    assert(alloc.LiveCount() == 0u);
    assert(alloc.QuarantinedCount() == 0u);

    for (uint32_t fb = 0u; fb < kBindlessReservedTextureSlots; ++fb) {
        assert(alloc.IsSlotReserved(fb));
        assert(!alloc.IsSlotLive(fb));
        assert(!alloc.Retire(fb, 1u));
    }
    assert(alloc.QuarantinedCount() == 0u);

    const uint32_t s0 = alloc.Allocate();
    const uint32_t s1 = alloc.Allocate();
    const uint32_t s2 = alloc.Allocate();
    const uint32_t s3 = alloc.Allocate();
    assert(s0 == 4u && s1 == 5u && s2 == 6u && s3 == 7u);
    assert(alloc.LiveCount() == 4u);
    assert(alloc.Allocate() == kInvalidBindlessSlot);

    assert(alloc.Retire(s0, 10u));
    assert(!alloc.Retire(s0, 10u));
    assert(!alloc.Retire(99u, 10u));
    assert(alloc.Retire(s1, 20u));
    assert(alloc.LiveCount() == 2u);
    assert(alloc.QuarantinedCount() == 2u);

    assert(alloc.ReclaimCompleted(9u) == 0u);
    assert(alloc.Allocate() == kInvalidBindlessSlot);
    assert(alloc.QuarantinedCount() == 2u);

    assert(alloc.ReclaimCompleted(10u) == 1u);
    assert(alloc.QuarantinedCount() == 1u);
    assert(alloc.TotalReclaimed() == 1u);
    const uint32_t reused = alloc.Allocate();
    assert(reused == s0);
    assert(alloc.LiveCount() == 3u);
    assert(alloc.Allocate() == kInvalidBindlessSlot);

    assert(alloc.Retire(s2, 15u));
    assert(alloc.QuarantinedCount() == 2u);
    assert(alloc.ReclaimCompleted(16u) == 1u);
    assert(alloc.QuarantinedCount() == 1u);
    assert(alloc.ReclaimCompleted(20u) == 1u);
    assert(alloc.QuarantinedCount() == 0u);
    assert(alloc.TotalReclaimed() == 3u);
}

static void TestSamplerDeduplicationAndQuarantine() {
    // 4 immutable built-in wrap samplers [0..3], dynamic slots [4..6] (capacity = 7).
    static_assert(kBindlessReservedSamplerSlots == 4u);
    assert(EncodeBindlessWrapMode(1u, 1u) == kBindlessSamplerRepeatRepeat);
    assert(EncodeBindlessWrapMode(0u, 0u) == kBindlessSamplerClampClamp);
    assert(EncodeBindlessWrapMode(0u, 1u) == kBindlessSamplerClampRepeat);
    assert(EncodeBindlessWrapMode(1u, 0u) == kBindlessSamplerRepeatClamp);

    BindlessSamplerTable table(7u, kBindlessReservedSamplerSlots);

    bool newly = false;
    const uint32_t slot_a = table.Acquire(0x1111ULL, newly);
    assert(slot_a == 4u && newly);

    const uint32_t slot_a2 = table.Acquire(0x1111ULL, newly);
    assert(slot_a2 == slot_a && !newly);
    assert(table.LiveCount() == 1u);
    assert(table.DedupHits() == 1u);

    uint32_t retired_slot = kInvalidBindlessSlot;
    assert(!table.Release(0x1111ULL, 5u, retired_slot));
    assert(retired_slot == kInvalidBindlessSlot);
    assert(table.LiveCount() == 1u);
    assert(table.QuarantinedCount() == 0u);

    assert(table.Release(0x1111ULL, 5u, retired_slot));
    assert(retired_slot == slot_a);
    assert(table.LiveCount() == 0u);
    assert(table.QuarantinedCount() == 1u);

    assert(table.Acquire(0x2222ULL, newly) == 5u && newly);
    assert(table.Acquire(0x3333ULL, newly) == 6u && newly);
    assert(table.Acquire(0x4444ULL, newly) == kInvalidBindlessSlot);

    assert(table.ReclaimCompleted(4u) == 0u);
    assert(table.ReclaimCompleted(5u) == 1u);
    assert(table.Acquire(0x4444ULL, newly) == slot_a && newly);
}

static void TestMaterialTableRefcountRetireAndPatch() {
    // Capacity = 4 -> slot 0 immutable default, slots [1..3] allocatable.
    BindlessMaterialTable mats(4u);
    assert(mats.LiveCount() == 1u);
    assert(!mats.Release(kBindlessDefaultMaterialSlot, 1u)); // Slot 0 immutable

    std::vector<uint32_t> dirty;
    mats.PopDirtyBatch(16u, dirty);
    assert(dirty.size() == 1u && dirty[0] == 0u);
    assert(!mats.HasDirtySlots());

    BindlessMaterialKey k1{};
    k1.base_entry = MakeDefaultGpuMaterialEntry();
    k1.base_entry.mat_key_hash = 0x11223344u;
    k1.tex_guest_addrs[kMatTexDiffuse0] = 0x800010000ULL;
    k1.tex_srgb_mask = 1u;
    k1.tex_present_mask = 1u;

    bool newly = false;
    const uint32_t id1 = mats.Acquire(k1, newly);
    assert(id1 == 1u && newly);
    // Dedup hit increments refcount to 2 and does not allocate a new slot.
    assert(mats.Acquire(k1, newly) == id1 && !newly);
    assert(mats.DedupHits() == 1u);
    assert(mats.LiveCount() == 2u); // slot 0 + id1

    // Patching live texture slot marks id1 dirty without breaking deduplication!
    mats.PopDirtyBatch(16u, dirty);
    assert(dirty.size() == 1u && dirty[0] == id1);
    assert(mats.PatchTexSlot(id1, kMatTexDiffuse0, 77u));
    assert(!mats.PatchTexSlot(id1, kMatTexDiffuse0, 77u)); // No-op on identical slot
    assert(mats.EntryAt(id1).tex_slots[kMatTexDiffuse0] == 77u);
    assert(mats.Acquire(k1, newly) == id1 && !newly); // Still deduplicates! refcount=3

    // Fill slots 2 and 3.
    BindlessMaterialKey k2 = k1;
    k2.base_entry.mat_key_hash = 0x22334455u;
    const uint32_t id2 = mats.Acquire(k2, newly);
    assert(id2 == 2u && newly);

    BindlessMaterialKey k3 = k1;
    k3.base_entry.mat_key_hash = 0x33445566u;
    const uint32_t id3 = mats.Acquire(k3, newly);
    assert(id3 == 3u && newly);

    // Table full -> new distinct material safely returns fallback slot 0.
    BindlessMaterialKey k4 = k1;
    k4.base_entry.mat_key_hash = 0x44556677u;
    assert(mats.Acquire(k4, newly) == kBindlessDefaultMaterialSlot && !newly);

    // Release id1 twice (refcount 3 -> 2 -> 1): stays live and NOT quarantined.
    assert(mats.RefCountAt(id1) == 3u && mats.SlotStateAt(id1) == 1u);
    assert(!mats.Release(id1, 10u));
    assert(!mats.Release(id1, 10u));
    assert(mats.IsLive(id1));
    assert(mats.RefCountAt(id1) == 1u && mats.SlotStateAt(id1) == 1u);
    assert(mats.QuarantinedCount() == 0u);

    // Final release (1 -> 0): enters quarantine at tick 10, resets entry to default.
    assert(mats.Release(id1, 10u));
    assert(!mats.IsLive(id1));
    assert(mats.RefCountAt(id1) == 0u && mats.SlotStateAt(id1) == 2u);
    assert(mats.QuarantinedCount() == 1u);
    assert(mats.EntryAt(id1).tex_slots[kMatTexDiffuse0] == kBindlessTexFallbackWhite);

    // Cannot reuse id1 before tick 10 completes.
    assert(mats.ReclaimCompleted(9u) == 0u);
    assert(mats.Acquire(k4, newly) == kBindlessDefaultMaterialSlot && !newly);

    // At tick 10, id1 is reclaimed and reused for k4!
    assert(mats.ReclaimCompleted(10u) == 1u);
    assert(mats.SlotStateAt(id1) == 0u);
    assert(mats.TotalReclaimed() == 1u);
    const uint32_t id4 = mats.Acquire(k4, newly);
    assert(id4 == id1 && newly);
    assert(mats.RefCountAt(id4) == 1u && mats.SlotStateAt(id4) == 1u);

    // Dirty batch pops in ascending sorted order for contiguous vkCmdCopyBuffer coalescing.
    mats.PopDirtyBatch(16u, dirty);
    assert(!dirty.empty());
    for (size_t i = 1u; i < dirty.size(); ++i) {
        assert(dirty[i - 1u] < dirty[i]);
    }

    // Regression guard: differing pad/tail bytes MUST NEVER break BindlessMaterialKey equality
    // or cause `Release()` to leave zombie dedup entries pointing at freed/reused slots
    // (Clang64/LLVM SROA left 8 unnamed tail-padding bytes uncopied under memcmp).
    BindlessMaterialKey kp1 = k4;
    BindlessMaterialKey kp2 = k4;
    kp1.pad[0] = 0xDEADBEEFu;
    kp1.pad[1] = 0x11223344u;
    kp1.pad[2] = 0x55667788u;
    kp2.pad[0] = 0xCAFEBABEu;
    kp2.pad[1] = 0x99AABBCCu;
    kp2.pad[2] = 0xDDEEFF00u;
    assert(kp1 == kp2);
    assert(kp1.Hash() == kp2.Hash());
    // Acquire with kp1 hits existing id4 (refcount 1 -> 2), release twice frees cleanly with zero zombies!
    assert(mats.Acquire(kp1, newly) == id4 && !newly);
    assert(mats.RefCountAt(id4) == 2u);
    assert(!mats.Release(id4, 20u));
    assert(mats.Release(id4, 20u));
    assert(!mats.IsLive(id4) && mats.SlotStateAt(id4) == 2u);
    assert(mats.ReclaimCompleted(20u) == 1u);
    assert(mats.SlotStateAt(id4) == 0u);
    // Re-acquiring with kp2 MUST allocate cleanly (`newly == true`, `SlotState == 1`, `RefCount == 1`)!
    const uint32_t id4_re = mats.Acquire(kp2, newly);
    assert(id4_re == id4 && newly);
    assert(mats.IsLive(id4_re) && mats.SlotStateAt(id4_re) == 1u && mats.RefCountAt(id4_re) == 1u);
}

static void TestTextureLookupIndexSrgbAndPriority() {
    BindlessTextureLookupIndex idx;
    const uint64_t va = 0x900040000ULL;

    uint32_t active = kInvalidBindlessSlot;
    // Register UNORM view (priority 1, mip-skipped) and sRGB view (priority 2, full mip).
    assert(idx.Insert(va, /*is_srgb=*/false, 10u, /*priority=*/1u, active));
    assert(active == 10u);
    assert(idx.Insert(va, /*is_srgb=*/true, 20u, /*priority=*/2u, active));
    assert(active == 20u);

    // sRGB and UNORM lookups remain strictly separated on the exact same guest VA.
    assert(idx.Lookup(va, false) == 10u);
    assert(idx.Lookup(va, true) == 20u);

    // Adding a full-mip UNORM view (priority 2) preempts mip-skipped UNORM view (priority 1).
    assert(idx.Insert(va, false, 11u, /*priority=*/2u, active));
    assert(active == 11u);
    assert(idx.Lookup(va, false) == 11u);

    // Adding a lower-priority sRGB view (priority 1) does NOT clobber full-mip sRGB view (20).
    assert(!idx.Insert(va, true, 21u, /*priority=*/1u, active));
    assert(active == 20u);
    assert(idx.Lookup(va, true) == 20u);

    // Removing the lower-priority sRGB view (21) keeps full-mip sRGB view (20) intact!
    uint32_t fb = kInvalidBindlessSlot;
    assert(!idx.Remove(va, true, 21u, fb));
    assert(fb == 20u);
    assert(idx.Lookup(va, true) == 20u);

    // Removing the full-mip UNORM view (11) cleanly falls back to remaining live view (10)!
    assert(idx.Remove(va, false, 11u, fb));
    assert(fb == 10u);
    assert(idx.Lookup(va, false) == 10u);

    // Removing final UNORM view (10) clears the UNORM key while leaving sRGB untouched!
    assert(idx.Remove(va, false, 10u, fb));
    assert(fb == kInvalidBindlessSlot);
    assert(idx.Lookup(va, false) == kInvalidBindlessSlot);
    assert(idx.Lookup(va, true) == 20u);

    // Equal-priority tie-break MUST prefer the NEWEST registration (1:1 parity with
    // `TextureCache::FindImage` last-match and `direct_assets_by_addr` newest-wins semantics),
    // and cleanly fall back to the older view if the newest is unregistered.
    assert(idx.KeyDepth(va, true) == 1u);
    assert(idx.Insert(va, true, 22u, /*priority=*/2u, active));
    assert(active == 22u);
    assert(idx.Lookup(va, true) == 22u);
    assert(idx.KeyDepth(va, true) == 2u);
    assert(idx.Remove(va, true, 22u, fb));
    assert(fb == 20u);
    assert(idx.Lookup(va, true) == 20u);
    assert(idx.KeyDepth(va, true) == 1u);
}

static void TestStagingRingTracker() {
    BindlessStagingRingTracker<4u> ring;
    uint64_t completed_tick = 0u;
    auto is_free = [&completed_tick](uint64_t tick) { return tick <= completed_tick; };

    const uint32_t r0 = ring.TryAcquire(is_free);
    ring.MarkSubmitted(r0, 10u);
    const uint32_t r1 = ring.TryAcquire(is_free);
    ring.MarkSubmitted(r1, 11u);
    const uint32_t r2 = ring.TryAcquire(is_free);
    ring.MarkSubmitted(r2, 12u);
    const uint32_t r3 = ring.TryAcquire(is_free);
    ring.MarkSubmitted(r3, 13u);
    assert(r0 == 0u && r1 == 1u && r2 == 2u && r3 == 3u);

    // All 4 slots are in flight -> must refuse to overwrite!
    assert(ring.TryAcquire(is_free) == kInvalidBindlessSlot);

    // Tick 9 still < 10 -> still busy.
    completed_tick = 9u;
    assert(ring.TryAcquire(is_free) == kInvalidBindlessSlot);

    // Tick 10 completes -> slot 0 becomes free!
    completed_tick = 10u;
    const uint32_t r0_reused = ring.TryAcquire(is_free);
    assert(r0_reused == 0u);
    ring.MarkSubmitted(r0_reused, 14u);
    assert(ring.TryAcquire(is_free) == kInvalidBindlessSlot);
}

static void TestGbufAuditStats() {
    BindlessGbufAuditStats st{};
    st.NoteSubmesh(GbufPsoBucket::Opaque1Layer, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::Opaque2LayerAlb, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::Opaque2LayerFull, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::AlphaCutout1L, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::Fallback, GbufFallbackReason::WindOrSkin);
    st.NoteSubmesh(GbufPsoBucket::Fallback, GbufFallbackReason::BoneOrObj);
    st.NoteSubmesh(GbufPsoBucket::Fallback, GbufFallbackReason::BoneOrObj);
    st.NoteSubmesh(GbufPsoBucket::Fallback, GbufFallbackReason::BoneOrObj);
    assert(st.total_static_submeshes == 8u);
    assert(st.CoveredSubmeshes() == 4u);
    assert(st.CoveragePercent() == 50.0);
    assert(st.MapStaticTotalSubmeshes() == 5u);
    assert(st.MapStaticCoveragePercent() == 80.0);
    assert(st.bucket_submeshes[static_cast<size_t>(GbufPsoBucket::AlphaCutout1L)] == 1u);
    assert(st.fallback_reasons[static_cast<size_t>(GbufFallbackReason::WindOrSkin)] == 1u);
    assert(st.fallback_reasons[static_cast<size_t>(GbufFallbackReason::BoneOrObj)] == 3u);
}

static void TestPendingMaterializeQueue() {
    BindlessPendingMaterializeQueue q;
    const BindlessTexLookupKey k0{0x800100000ULL, true};
    const BindlessTexLookupKey k1{0x800200000ULL, false};
    const BindlessTexLookupKey k2{0x800300000ULL, true};
    const std::array<uint32_t, 8> t0{1u, 2u, 3u, 4u, 5u, 6u, 7u, 0u};
    const std::array<uint32_t, 8> t1{11u, 12u, 13u, 14u, 15u, 16u, 17u, 0u};

    assert(q.CacheTSharp(k0, t0));
    assert(!q.CacheTSharp(k0, t0)); // Update existing -> false
    assert(q.CacheTSharp(k1, t1));
    assert(q.CachedTSharpCount() == 2u);
    std::array<uint32_t, 8> readback{};
    assert(q.TryGetCachedTSharp(k0, readback) && readback[0] == 1u && readback[6] == 7u);
    assert(!q.TryGetCachedTSharp(k2, readback));

    // Deduplicated enqueue.
    assert(q.Enqueue(k0));
    assert(!q.Enqueue(k0));
    assert(q.Enqueue(k1));
    assert(q.Enqueue(k2)); // No T# cached -> skipped cleanly on PopBatch
    assert(q.PendingCount() == 3u);

    // Rate-limited pop of 1 item.
    std::vector<BindlessPendingMaterializeQueue::BatchItem> batch;
    q.PopBatch(1u, [](const BindlessTexLookupKey&) { return true; }, batch);
    assert(batch.size() == 1u);
    assert(batch[0].key == k0 && batch[0].tsharp[0] == 1u && batch[0].retries == 0u);

    // Retry cap stops after kMaxRetries.
    assert(q.RequeueForRetry(k0, 0u));
    assert(!q.RequeueForRetry(k0, 1u)); // Already queued
    assert(!q.RequeueForRetry(k0, BindlessPendingMaterializeQueue::kMaxRetries - 1u));

    // EraseKey cancels pending & cached T# on material retirement.
    q.EraseKey(k1);
    q.PopBatch(8u, [](const BindlessTexLookupKey&) { return true; }, batch);
    assert(batch.size() == 1u);
    assert(batch[0].key == k0 && batch[0].retries == 1u);
    assert(q.Empty());
}

static void TestEntityDolSlotReactiveEvictAndRebind() {
    struct MockEntityCold {
        uint16_t dol1_slot{0xFFFFu};
        uint16_t dol2_slot{0xFFFFu};
    };

    BindlessSlotAllocator tex_alloc(64u, kBindlessReservedTextureSlots);
    BindlessTextureLookupIndex lookup;
    EntityDolSlotTracker tracker;
    tracker.Reset(16u);
    std::vector<MockEntityCold> cpu_cold(16u);

    const uint64_t va_dol1 = 0x810010000ULL;
    const uint64_t va_dol2_a = 0x810020000ULL;
    const uint64_t va_dol2_b = 0x810030000ULL;
    const uint64_t va_alien = 0x810090000ULL;

    const uint32_t s_dol1 = tex_alloc.Allocate();
    const uint32_t s_dol2_a = tex_alloc.Allocate();
    const uint32_t s_dol2_b = tex_alloc.Allocate();
    uint32_t active = kInvalidBindlessSlot;
    assert(lookup.Insert(va_dol1, false, s_dol1, 2u, active) && active == s_dol1);
    assert(lookup.Insert(va_dol2_a, false, s_dol2_a, 2u, active) && active == s_dol2_a);
    assert(lookup.Insert(va_dol2_b, false, s_dol2_b, 2u, active) && active == s_dol2_b);

    std::vector<BindlessTexLookupKey> enqueued;
    uint32_t sub_balance = 0u;
    auto do_lookup = [&](uint64_t va, bool is_srgb) { return lookup.Lookup(va, is_srgb); };
    auto on_sub = [&](const BindlessTexLookupKey&) { ++sub_balance; };
    auto on_unsub = [&](const BindlessTexLookupKey&) {
        assert(sub_balance > 0u);
        --sub_balance;
    };
    auto on_enqueue = [&](uint64_t va, bool is_srgb) {
        enqueued.push_back(BindlessTexLookupKey{va, is_srgb});
    };

    // Two entities share DOL1 (`va_dol1`) and use distinct DOL2 (`va_dol2_a`, `va_dol2_b`).
    tracker.SetEntityDols(3u, va_dol1, false, va_dol2_a, false, cpu_cold[3], do_lookup, on_sub,
                          on_unsub, on_enqueue);
    tracker.SetEntityDols(7u, va_dol1, false, va_dol2_b, false, cpu_cold[7], do_lookup, on_sub,
                          on_unsub, on_enqueue);
    assert(cpu_cold[3].dol1_slot == s_dol1 && cpu_cold[3].dol2_slot == s_dol2_a);
    assert(cpu_cold[7].dol1_slot == s_dol1 && cpu_cold[7].dol2_slot == s_dol2_b);
    assert(tracker.PendingEntityCount() == 0u);
    assert(tracker.TrackedKeyCount() == 3u);
    assert(sub_balance == 4u);
    assert(enqueued.empty());

    // Simulate TextureCache eviction of `va_dol2_a` (`UnregisterSampledImageView` + quarantine).
    uint32_t fallback_slot = kInvalidBindlessSlot;
    assert(lookup.Remove(va_dol2_a, false, s_dol2_a, fallback_slot));
    assert(fallback_slot == kInvalidBindlessSlot);
    assert(tex_alloc.Retire(s_dol2_a, 10u));

    uint32_t dirty_min = UINT32_MAX, dirty_max = 0u;
    const uint32_t patched_evict = tracker.ApplyTexSlotChange(
        BindlessTexLookupKey{va_dol2_a, false}, fallback_slot, cpu_cold, dirty_min, dirty_max,
        on_enqueue);
    assert(patched_evict == 1u);
    assert(cpu_cold[3].dol2_slot == 0xFFFFu);
    assert(cpu_cold[3].dol1_slot == s_dol1);
    assert(cpu_cold[7].dol2_slot == s_dol2_b);
    assert(dirty_min == 3u && dirty_max == 4u);
    assert(tracker.PendingEntityCount() == 1u);
    assert(enqueued.size() == 1u && enqueued[0].guest_addr == va_dol2_a && !enqueued[0].is_srgb);

    // Reclaim retired `s_dol2_a` and hand the EXACT SAME bindless slot to an alien texture.
    assert(tex_alloc.ReclaimCompleted(10u) == 1u);
    const uint32_t s_alien = tex_alloc.Allocate();
    assert(s_alien == s_dol2_a);
    assert(lookup.Insert(va_alien, false, s_alien, 2u, active) && active == s_alien);
    dirty_min = UINT32_MAX;
    dirty_max = 0u;
    assert(tracker.ApplyTexSlotChange(BindlessTexLookupKey{va_alien, false}, active, cpu_cold,
                                      dirty_min, dirty_max, on_enqueue) == 0u);
    // Entity 3 MUST remain safely at 0xFFFFu and NEVER sample the alien texture in `s_dol2_a`!
    assert(cpu_cold[3].dol2_slot == 0xFFFFu);
    assert(dirty_min == UINT32_MAX && dirty_max == 0u);

    // Materialize `va_dol2_a` back into a brand-new bindless slot -> entity 3 auto-heals!
    const uint32_t s_dol2_a_new = tex_alloc.Allocate();
    assert(s_dol2_a_new != s_dol2_a);
    assert(lookup.Insert(va_dol2_a, false, s_dol2_a_new, 2u, active) && active == s_dol2_a_new);
    const uint32_t patched_rebind = tracker.ApplyTexSlotChange(
        BindlessTexLookupKey{va_dol2_a, false}, active, cpu_cold, dirty_min, dirty_max, on_enqueue);
    assert(patched_rebind == 1u);
    assert(cpu_cold[3].dol2_slot == s_dol2_a_new);
    assert(dirty_min == 3u && dirty_max == 4u);
    assert(tracker.PendingEntityCount() == 0u);

    // Tombstone entities -> clean refcount unsubscribe & zero leaked keys.
    tracker.ClearEntity(3u, on_unsub);
    assert(tracker.TrackedKeyCount() == 2u); // `va_dol1` still owned by entity 7
    assert(sub_balance == 2u);
    tracker.ClearEntity(7u, on_unsub);
    assert(tracker.TrackedKeyCount() == 0u);
    assert(sub_balance == 0u);
}

static void TestRetireRangeAndPostRetireCallback() {
    // 1. RetireRange (`EraseRange`) clears cached T# + pending queue for [addr, addr + size)
    //    without touching neighbors, preventing ghost-texture re-enqueue.
    BindlessPendingMaterializeQueue q;
    const BindlessTexLookupKey k_before{0x81FFF0000ULL, false};
    const BindlessTexLookupKey k_in0{0x820000000ULL, false};
    const BindlessTexLookupKey k_in1{0x820018000ULL, true};
    const BindlessTexLookupKey k_end{0x820040000ULL, false}; // exclusive end
    const std::array<uint32_t, 8> ts{10u, 20u, 30u, 40u, 50u, 60u, 70u, 0u};

    assert(q.CacheTSharp(k_before, ts));
    assert(q.CacheTSharp(k_in0, ts));
    assert(q.CacheTSharp(k_in1, ts));
    assert(q.CacheTSharp(k_end, ts));
    assert(q.Enqueue(k_before));
    assert(q.Enqueue(k_in0));
    assert(q.Enqueue(k_in1));
    assert(q.Enqueue(k_end));

    const size_t erased = q.EraseRange(0x820000000ULL, 0x40000ULL);
    assert(erased == 4u); // 2 T# entries + 2 queued entries
    assert(!q.HasCachedTSharp(k_in0) && !q.HasCachedTSharp(k_in1));
    assert(q.HasCachedTSharp(k_before) && q.HasCachedTSharp(k_end));

    // Simulating RepatchMaterialsForTexKeyLocked guard: retired keys without T# are NOT re-enqueued.
    assert(!(q.HasCachedTSharp(k_in0) && q.Enqueue(k_in0)));

    // 2. PopBatch predicate accepts keys held solely by external_tex_sub_refs_ (entity DOL1/DOL2).
    std::unordered_map<BindlessTexLookupKey, uint32_t, BindlessTexLookupKeyHash> ext_refs;
    ext_refs[k_before] = 1u; // DOL-only subscriber (no material subscriber!)
    ext_refs[k_end] = 1u;
    std::vector<BindlessPendingMaterializeQueue::BatchItem> batch;
    q.PopBatch(
        8u,
        [&](const BindlessTexLookupKey& k) noexcept {
            return ext_refs.find(k) != ext_refs.end();
        },
        batch);
    assert(batch.size() == 2u);
    assert((batch[0].key == k_before && batch[1].key == k_end) ||
           (batch[0].key == k_end && batch[1].key == k_before));
    assert(q.Empty());

    // 3. BindlessSlotAllocator::ReclaimCompletedIf reports exact reclaimed slots strictly post-tick
    //    (used to overwrite Vulkan descriptors only after retire_tick finishes: VUID 03047).
    BindlessSlotAllocator alloc(32u, kBindlessReservedTextureSlots);
    const uint32_t s0 = alloc.Allocate();
    const uint32_t s1 = alloc.Allocate();
    const uint32_t s2 = alloc.Allocate();
    assert(alloc.Retire(s0, 20u));
    assert(alloc.Retire(s1, 10u)); // Unsorted tick forces unsorted quarantine scan
    assert(alloc.Retire(s2, 30u));

    std::vector<uint32_t> reclaimed_slots;
    assert(alloc.ReclaimCompletedIf([](uint64_t t) { return t <= 5u; },
                                    [&](uint32_t s) { reclaimed_slots.push_back(s); }) == 0u);
    assert(reclaimed_slots.empty());

    assert(alloc.ReclaimCompletedIf([](uint64_t t) { return t <= 15u; },
                                    [&](uint32_t s) { reclaimed_slots.push_back(s); }) == 1u);
    assert(reclaimed_slots.size() == 1u && reclaimed_slots[0] == s1);

    reclaimed_slots.clear();
    assert(alloc.ReclaimCompletedIf([](uint64_t t) { return t <= 30u; },
                                    [&](uint32_t s) { reclaimed_slots.push_back(s); }) == 2u);
    assert(reclaimed_slots.size() == 2u);
    assert((reclaimed_slots[0] == s0 && reclaimed_slots[1] == s2) ||
           (reclaimed_slots[0] == s2 && reclaimed_slots[1] == s0));

    // 4. BindlessStagingRingTracker::OldestInFlightTick() returns exact oldest tick for wait flush.
    BindlessStagingRingTracker<4u> ring;
    ring.Reset();
    assert(ring.OldestInFlightTick() == 0u);
    ring.MarkSubmitted(0u, 105u);
    ring.MarkSubmitted(1u, 102u);
    ring.MarkSubmitted(2u, 108u);
    ring.MarkSubmitted(3u, 104u);
    assert(ring.OldestInFlightTick() == 102u);
}

static void TestPromoteSlotFromGpuRt() {
    BindlessSlotAllocator tex_alloc(32u, kBindlessReservedTextureSlots);
    std::vector<BindlessTexSlotMeta> meta(32u);
    BindlessTextureLookupIndex lookup;
    BindlessMaterialTable mat_table(32u);

    const uint64_t va = 0x830040000ULL;
    // Simulate ImageView created while `GpuModified` was temporarily set during DirectUpload:
    // `is_gpu_rt = 1`, `lookup_eligible = 0` (NOT inserted into `tex_lookup_`), `view_guest_addr = 0`.
    const uint32_t slot = tex_alloc.Allocate();
    assert(slot != kInvalidBindlessSlot && !tex_alloc.IsSlotReserved(slot));
    meta[slot] = BindlessTexSlotMeta{
        .guest_addr = va,
        .width = 512u,
        .height = 512u,
        .vk_format = 132u,
        .is_srgb = 1u,
        .is_gpu_rt = 1u,
        .lookup_eligible = 0u,
        .live = 1u,
    };
    uint64_t view_bindless_guest_addr = 0u;
    assert(lookup.Lookup(va, true) == kInvalidBindlessSlot);

    // Material subscribes while texture is unindexed -> waits on fallback white slot 0.
    BindlessMaterialKey mkey{};
    mkey.base_entry = MakeDefaultGpuMaterialEntry();
    mkey.tex_guest_addrs[kMatTexDiffuse0] = va;
    mkey.tex_srgb_mask = static_cast<uint16_t>(1u << kMatTexDiffuse0);
    mkey.tex_present_mask = static_cast<uint16_t>(1u << kMatTexDiffuse0);
    bool newly = false;
    const uint32_t mat_id = mat_table.Acquire(mkey, newly);
    assert(newly && mat_id != kBindlessDefaultMaterialSlot);
    assert(mat_table.EntryAt(mat_id).tex_slots[kMatTexDiffuse0] == kBindlessTexFallbackWhite);

    // `MarkDirectImmutableAsset` clears `GpuModified` -> promotes existing view non-destructively!
    uint32_t active_slot = kInvalidBindlessSlot;
    bool active_changed = false;
    assert(PromoteTexSlotFromGpuRt(slot, va, true, /*lookup_priority=*/2u, tex_alloc, meta, lookup,
                                   active_slot, active_changed));
    assert(active_changed && active_slot == slot);
    assert(meta[slot].is_gpu_rt == 0u);
    assert(meta[slot].lookup_eligible == 1u);
    assert(meta[slot].guest_addr == va);
    assert(lookup.Lookup(va, true) == slot);
    view_bindless_guest_addr = va;

    // Material immediately repatches from fallback slot 0 to promoted `slot`.
    assert(mat_table.PatchTexSlot(mat_id, kMatTexDiffuse0, static_cast<uint16_t>(active_slot)));
    assert(mat_table.EntryAt(mat_id).tex_slots[kMatTexDiffuse0] == slot);

    // Promoting again is strictly idempotent (no-op once `is_gpu_rt == 0`).
    active_slot = kInvalidBindlessSlot;
    active_changed = false;
    assert(!PromoteTexSlotFromGpuRt(slot, va, true, 2u, tex_alloc, meta, lookup, active_slot,
                                    active_changed));
    assert(!active_changed);

    // Subsequent `UnregisterSampledImageView` using updated `view_bindless_guest_addr` cleanly removes key!
    uint32_t fallback_slot = kInvalidBindlessSlot;
    assert(lookup.Remove(view_bindless_guest_addr, true, slot, fallback_slot));
    assert(fallback_slot == kInvalidBindlessSlot);
    assert(lookup.Lookup(va, true) == kInvalidBindlessSlot);
    assert(lookup.KeyCount() == 0u);
    assert(tex_alloc.Retire(slot, 50u));
    assert(!PromoteTexSlotFromGpuRt(slot, va, true, 2u, tex_alloc, meta, lookup, active_slot,
                                    active_changed));
}

static void TestCpuUploadedTexVsGpuRtPredicate() {
    // Plain host-uploaded sampled texture -> NOT a GPU RT.
    assert(!IsBindlessImageGpuRt(false, false, false, false, false, false));
    // Streaming `usage_mode == 0` `DirectUploadTextureSubresource` world texture
    // (`GpuModified | CpuUploadedTex`, zero RT/storage/depth/target flags) -> NOT a GPU RT!
    assert(!IsBindlessImageGpuRt(false, false, false, false, true, true));
    // Real GPU render/depth/storage/active targets -> ALWAYS a GPU RT (even if CpuUploadedTex set).
    assert(IsBindlessImageGpuRt(true, false, false, false, true, true));
    assert(IsBindlessImageGpuRt(false, true, false, false, true, true));
    assert(IsBindlessImageGpuRt(false, false, true, false, true, true));
    assert(IsBindlessImageGpuRt(false, false, false, true, true, true));
    assert(IsBindlessImageGpuRt(true, false, false, false, false, false));
    // GPU-written/copied target without `CpuUploadedTex` -> IS a GPU RT.
    assert(IsBindlessImageGpuRt(false, false, false, false, true, false));
}

static void TestRetiredEntityBitsetAndReactiveResync() {
    // End-to-end simulation of Bug B reactive texture-retire bridge:
    //   1. `BindlessPendingMaterializeQueue::EraseRange` removes T# for retired TPF block
    //   2. Affected `mat_id` (matA) is collected into `retired_mat_ids` (unrelated matB untouched)
    //   3. Entities referencing matA are marked in `RetiredEntityBitset`
    //   4. Fast-path `TestAndClear(465)` and batched `Drain()` extract every marked slot exactly once.
    BindlessMaterialTable mat_table(64u);
    BindlessPendingMaterializeQueue q;

    const uint64_t va_retired = 0x112b154000ULL;
    const uint64_t va_keep    = 0x112b900000ULL;
    const BindlessTexLookupKey k_retired{va_retired, true};
    const BindlessTexLookupKey k_keep{va_keep, true};
    const std::array<uint32_t, 8> dummy_tsharp = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 0u};
    q.CacheTSharp(k_retired, dummy_tsharp);
    q.CacheTSharp(k_keep, dummy_tsharp);
    assert(q.HasCachedTSharp(k_retired) && q.HasCachedTSharp(k_keep));

    BindlessMaterialKey mkey_a{};
    mkey_a.base_entry = MakeDefaultGpuMaterialEntry();
    mkey_a.tex_guest_addrs[kMatTexDiffuse0] = va_retired;
    mkey_a.tex_srgb_mask = 1u;
    mkey_a.tex_present_mask = 1u;
    bool newly = false;
    const uint32_t mat_a = mat_table.Acquire(mkey_a, newly);
    assert(newly && mat_a != kBindlessDefaultMaterialSlot);

    BindlessMaterialKey mkey_b{};
    mkey_b.base_entry = MakeDefaultGpuMaterialEntry();
    mkey_b.tex_guest_addrs[kMatTexDiffuse0] = va_keep;
    mkey_b.tex_srgb_mask = 1u;
    mkey_b.tex_present_mask = 1u;
    const uint32_t mat_b = mat_table.Acquire(mkey_b, newly);
    assert(newly && mat_b != kBindlessDefaultMaterialSlot && mat_b != mat_a);

    // RetireRange covers va_retired -> erases T# for k_retired only, flags mat_a.
    assert(q.EraseRange(va_retired - 0x4000ULL, 0x8000ULL) == 1u);
    assert(!q.HasCachedTSharp(k_retired) && q.HasCachedTSharp(k_keep));

    std::vector<uint32_t> retired_mats;
    if (!q.HasCachedTSharp(k_retired) && mat_table.IsLive(mat_a)) {
        retired_mats.push_back(mat_a);
    }
    assert(retired_mats.size() == 1u && retired_mats[0] == mat_a);

    // Map retired mat_a -> live entities {0, 63, 64, 465, 16383}; unrelated entity 500 uses mat_b.
    struct MockInst { uint32_t eslot; uint32_t mat_id; };
    const std::vector<MockInst> insts = {
        {0u, mat_a}, {63u, mat_a}, {64u, mat_a}, {465u, mat_a}, {500u, mat_b}, {16383u, mat_a},
    };
    RetiredEntityBitset bits{};
    assert(!bits.HasAny());
    for (const auto& inst : insts) {
        if (std::binary_search(retired_mats.begin(), retired_mats.end(), inst.mat_id)) {
            bits.Mark(inst.eslot);
        }
    }
    // Out-of-range mark/consume must be safe no-ops.
    bits.Mark(RetiredEntityBitset::kMaxEntities);
    assert(!bits.TestAndClear(RetiredEntityBitset::kMaxEntities));
    assert(bits.HasAny());

    // Fast-path single-entity consume (`eslot = 465` plastic tree case).
    assert(bits.TestAndClear(465u));
    assert(!bits.TestAndClear(465u));
    assert(!bits.TestAndClear(500u));

    // Partial Drain (max_count = 2) drains {0, 63} and keeps `HasAny() == true` for {64, 16383}.
    uint32_t out[16]{};
    const uint32_t n1 = bits.Drain(out, 2u);
    assert(n1 == 2u && out[0] == 0u && out[1] == 63u);
    assert(bits.HasAny());

    // Remaining Drain returns {64, 16383} and clears `HasAny() == false`.
    const uint32_t n2 = bits.Drain(out, 16u);
    assert(n2 == 2u && out[0] == 64u && out[1] == 16383u);
    assert(!bits.HasAny());
    assert(bits.Drain(out, 16u) == 0u);

    // Step 3.2m generation-safe ABA guard:
    //   - `Mark(1550, gen=42)` MUST NOT trigger `TestAndClear(1550, cur_gen=43)` on a freshly
    //     recycled occupant with newer generation 43, and MUST preserve the bit for `Drain`.
    //   - `Drain` returns `(eslot=1550, gen=42)` so CPU 1 skips `rec.entityGen (43) > reqGen (42)`.
    //   - `Mark(1550, 42)` followed by `Mark(1550, 44)` keeps monotonic max gen `44`, matching
    //     `cur_gen == 44` and `cur_gen == 43` (any gen <= 44 is dead on CPU 3).
    bits.ClearAll();
    bits.Mark(1550u, 42u);
    assert(!bits.TestAndClear(1550u, 43u)); // Newer occupant (gen 43) protected!
    assert(bits.HasAny());
    uint32_t out_gens[16]{};
    const uint32_t ng1 = bits.Drain(out, 16u, out_gens);
    assert(ng1 == 1u && out[0] == 1550u && out_gens[0] == 42u);
    assert(!bits.HasAny());

    bits.Mark(1550u, 44u);
    bits.Mark(1550u, 42u); // Older late mark must NEVER downgrade monotonic expected_gen 44 -> 42!
    assert(!bits.TestAndClear(1550u, 45u));
    assert(bits.TestAndClear(1550u, 44u));
    assert(!bits.TestAndClear(1550u, 44u));
}

static void TestDolFormatValidationAndReactiveRetire() {
    // Valid Bloodborne DOL1/DOL2 formats: BC7_UNORM (145), BC6H (143/144), HDR floats (97/109/122),
    // and 1x1 engine default RGBA8/BGRA8 (37/44).
    assert(IsValidDolTextureFormat(145u, 1024u, 512u));
    assert(IsValidDolTextureFormat(143u, 512u, 512u));
    assert(IsValidDolTextureFormat(144u, 512u, 512u));
    assert(IsValidDolTextureFormat(97u, 128u, 128u));
    assert(IsValidDolTextureFormat(109u, 64u, 64u));
    assert(IsValidDolTextureFormat(122u, 64u, 64u));
    assert(IsValidDolTextureFormat(37u, 1u, 1u));
    assert(IsValidDolTextureFormat(44u, 1u, 1u));

    // Reject alien recycled formats: BC1 (131..134, e.g. eslot=1550 2048x2048 fmt=133 bug),
    // BC2/BC3/BC4/BC5, BC7_SRGB (146), and non-1x1 RGBA8/BGRA8.
    assert(!IsValidDolTextureFormat(131u, 2048u, 2048u));
    assert(!IsValidDolTextureFormat(133u, 2048u, 2048u));
    assert(!IsValidDolTextureFormat(137u, 1024u, 1024u));
    assert(!IsValidDolTextureFormat(141u, 1024u, 1024u));
    assert(!IsValidDolTextureFormat(146u, 1024u, 512u));
    assert(!IsValidDolTextureFormat(37u, 256u, 256u));
    assert(!IsValidDolTextureFormat(44u, 256u, 256u));
    assert(!IsValidDolTextureFormat(0u, 1u, 1u));

    // End-to-end EntityDolSlotTracker reactive retire + alien format rejection:
    struct MockCold {
        uint16_t dol1_slot{0xFFFFu};
        uint16_t dol2_slot{0xFFFFu};
    };
    EntityDolSlotTracker tracker;
    tracker.Reset(2048u);
    std::vector<MockCold> cold(2048u);
    const uint64_t dol1_va = 0x10d9785b00ULL;
    const uint64_t dol2_va = 0x10d9800000ULL;
    const BindlessTexLookupKey k1{dol1_va, false};

    RetiredEntityBitset retired_bits{};
    auto slot_is_bc7 = [](uint32_t s) noexcept { return s == 400u || s == 401u; };
    tracker.SetEntityDolsChecked(
        1550u, dol1_va, false, dol2_va, false, cold[1550u],
        [](uint64_t va, bool) noexcept -> uint32_t {
            if (va == 0x10d9785b00ULL) return 400u;
            if (va == 0x10d9800000ULL) return 401u;
            return kInvalidBindlessSlot;
        },
        [](const BindlessTexLookupKey&) noexcept {},
        [](const BindlessTexLookupKey&) noexcept {},
        [](uint64_t, bool) noexcept {},
        slot_is_bc7,
        [&](uint32_t es) noexcept { retired_bits.Mark(es, 77u); });
    assert(cold[1550u].dol1_slot == 400u && cold[1550u].dol2_slot == 401u);
    assert(!retired_bits.HasAny());

    // 1) Simulate `NoteGuestTextureRangeRetired` hitting DOL1 (`external_tex_sub_refs_`):
    //    `ResetRetiredKeySubscribers` immediately resets `dol1_slot = 0xFFFFu` and returns `1550`.
    uint32_t dmin = UINT32_MAX, dmax = 0u;
    std::vector<uint32_t> affected;
    const uint32_t resets =
        tracker.ResetRetiredKeySubscribers(k1, cold, dmin, dmax, affected);
    assert(resets == 1u && cold[1550u].dol1_slot == 0xFFFFu && cold[1550u].dol2_slot == 401u);
    assert(dmin == 1550u && dmax == 1551u);
    assert(affected.size() == 1u && affected[0] == 1550u);
    for (uint32_t es : affected) {
        retired_bits.Mark(es, 77u);
    }
    assert(retired_bits.TestAndClear(1550u, 77u));

    // 2) Simulate an alien `BC1` texture (slot 4358) reusing `dol1_va` before CPU 1 drains:
    //    `ApplyTexSlotChangeChecked` MUST refuse to bind slot 4358 and MUST re-mark `1550`!
    dmin = UINT32_MAX;
    dmax = 0u;
    tracker.ApplyTexSlotChangeChecked(
        k1, 4358u, cold, dmin, dmax, [](uint64_t, bool) noexcept {},
        [](uint32_t s) noexcept { return s != 4358u; }, // 4358 fails IsValidDolTextureFormat
        [&](uint32_t es) noexcept { retired_bits.Mark(es, 77u); });
    assert(cold[1550u].dol1_slot == 0xFFFFu); // Never bound alien BC1 slot!
    assert(retired_bits.TestAndClear(1550u, 77u));

    // 3) Simulate `SetEntityDolsChecked` at registration when VA already holds alien BC1 slot:
    tracker.SetEntityDolsChecked(
        1551u, dol1_va, false, 0ULL, false, cold[1551u],
        [](uint64_t, bool) noexcept -> uint32_t { return 4358u; },
        [](const BindlessTexLookupKey&) noexcept {},
        [](const BindlessTexLookupKey&) noexcept {},
        [](uint64_t, bool) noexcept {},
        [](uint32_t s) noexcept { return s != 4358u; },
        [&](uint32_t es) noexcept { retired_bits.Mark(es, 88u); });
    assert(cold[1551u].dol1_slot == 0xFFFFu);
    assert(retired_bits.TestAndClear(1551u, 88u));
}

static void TestWave0BindlessLimitsAndAnisoHelper() {
    // Wave 0 P0-5: Low-VRAM (8 GiB) Bindless capacity raised to >= 16384 to prevent exhaustion.
    static_assert(kBindlessMaxTexturesLowVram >= 16384u);
    static_assert(kBindlessMaxMaterialsLowVram >= 16384u);
    // Wave 0 P0-4: Binding 1 holds strictly the 4 immutable wrap samplers (0..3).
    static_assert(kBindlessMaxSamplersDefault == 4u);

    // Wave 0 P0-4 + PS4 native AF parity: `0`/`1` ("Off / Default") matches Bloodborne PS4's native
    // 4x material sampler presets (`GXStatePresetCache` slots 8..15, 17 @ `0x21aeca0`), clamped to HW.
    assert(ResolveBindlessAnisoLevel(16, false, 16.0f) == 1.0f);
    assert(ResolveBindlessAnisoLevel(0, true, 16.0f) == 4.0f);
    assert(ResolveBindlessAnisoLevel(1, true, 16.0f) == 4.0f);
    assert(ResolveBindlessAnisoLevel(0, true, 2.0f) == 2.0f);
    assert(ResolveBindlessAnisoLevel(4, true, 16.0f) == 4.0f);
    assert(ResolveBindlessAnisoLevel(8, true, 16.0f) == 8.0f);
    assert(ResolveBindlessAnisoLevel(16, true, 16.0f) == 16.0f);
    assert(ResolveBindlessAnisoLevel(16, true, 8.0f) == 8.0f);
    assert(ResolveBindlessAnisoLevel(32, true, 16.0f) == 16.0f);
    assert(ResolveBindlessAnisoLevel(16, true, 0.5f) == 1.0f);

    // Wave 0 P1-10: `EntityDolSlotTracker` optional `out_dirty_eslots` reports exact mutated slots.
    struct MockColdEntry {
        uint16_t dol1_slot{0xFFFFu};
        uint16_t dol2_slot{0xFFFFu};
    };
    EntityDolSlotTracker tracker;
    tracker.Reset(1024u);
    std::vector<MockColdEntry> cold(1024u);
    const uint64_t dol_va = 0x10a0000000ULL;
    tracker.SetEntityDols(
        5u, dol_va, false, 0u, false, cold[5],
        [](uint64_t, bool) { return kInvalidBindlessSlot; },
        [](const BindlessTexLookupKey&) {}, [](const BindlessTexLookupKey&) {},
        [](uint64_t, bool) {});
    tracker.SetEntityDols(
        900u, dol_va, false, 0u, false, cold[900],
        [](uint64_t, bool) { return kInvalidBindlessSlot; },
        [](const BindlessTexLookupKey&) {}, [](const BindlessTexLookupKey&) {},
        [](uint64_t, bool) {});

    uint32_t dmin = UINT32_MAX, dmax = 0u;
    std::vector<uint32_t> exact_dirty;
    const uint32_t updated = tracker.ApplyTexSlotChangeChecked(
        BindlessTexLookupKey{dol_va, false}, 77u, cold, dmin, dmax, [](uint64_t, bool) {},
        [](uint32_t) { return true; }, [](uint32_t) {}, &exact_dirty);
    assert(updated == 2u);
    assert(exact_dirty.size() == 2u);
    std::sort(exact_dirty.begin(), exact_dirty.end());
    assert(exact_dirty[0] == 5u && exact_dirty[1] == 900u);
    assert(cold[5].dol1_slot == 77u && cold[900].dol1_slot == 77u);
}

static void TestBindlessAnisoSyncReentrancyAndOrder() {
    // Wave 0 hotfix: prove `TrySyncBindlessAniso` blocks recursive re-entry from inside
    // `Finish()` (e.g. PreSubmitCallback) and preserves strict Create->Finish->Update->Commit order.
    bool syncing = false;
    float active = 16.0f;
    std::vector<int> trace;
    int finish_calls = 0;
    int reentrant_attempts = 0;
    bool old_destroyed = false;

    // 1. Unchanged AF -> 0-cost no-op.
    assert(!TrySyncBindlessAniso(
        syncing, active, 16.0f,
        [&](float) { trace.push_back(1); return true; },
        [&]() { trace.push_back(2); },
        [&]() { trace.push_back(3); },
        [&]() { trace.push_back(4); }));
    assert(trace.empty() && !syncing && active == 16.0f);

    // 2. Live AF change (16x -> 4x) with forced re-entrant call inside Finish():
    //    re-entry MUST be rejected immediately without recursion, and old samplers destroyed last.
    const bool ok = TrySyncBindlessAniso(
        syncing, active, 4.0f,
        [&](float aniso) {
            assert(aniso == 4.0f && syncing && !old_destroyed);
            trace.push_back(1);
            return true;
        },
        [&]() {
            ++finish_calls;
            assert(syncing && !old_destroyed);
            trace.push_back(2);
            // Simulate PreSubmitCallback trying to re-enter SyncImmutableSamplersAf().
            ++reentrant_attempts;
            const bool nested = TrySyncBindlessAniso(
                syncing, active, 4.0f,
                [&](float) { trace.push_back(99); return true; },
                [&]() { trace.push_back(99); },
                [&]() { trace.push_back(99); },
                [&]() { trace.push_back(99); });
            assert(!nested);
        },
        [&]() {
            assert(finish_calls == 1 && !old_destroyed);
            trace.push_back(3);
        },
        [&]() {
            assert(finish_calls == 1 && trace.size() == 3u && trace[2] == 3);
            old_destroyed = true;
            trace.push_back(4);
        });
    assert(ok && !syncing && active == 4.0f && old_destroyed);
    assert(finish_calls == 1 && reentrant_attempts == 1);
    assert((trace == std::vector<int>{1, 2, 3, 4}));

    // 3. Sampler creation failure resets RAII reentrancy guard and never calls Finish/Update/Commit.
    trace.clear();
    const bool fail_ok = TrySyncBindlessAniso(
        syncing, active, 8.0f,
        [&](float) { trace.push_back(10); return false; },
        [&]() { trace.push_back(20); },
        [&]() { trace.push_back(30); },
        [&]() { trace.push_back(40); });
    assert(!fail_ok && !syncing && active == 4.0f);
    assert((trace == std::vector<int>{10}));
}

int main() {
    TestEnvParser();
    TestMaterialEntryLayoutAndHash();
    TestSlotAllocatorQuarantineAndFallbackProtection();
    TestSamplerDeduplicationAndQuarantine();
    TestMaterialTableRefcountRetireAndPatch();
    TestTextureLookupIndexSrgbAndPriority();
    TestStagingRingTracker();
    TestGbufAuditStats();
    TestPendingMaterializeQueue();
    TestEntityDolSlotReactiveEvictAndRebind();
    TestRetireRangeAndPostRetireCallback();
    TestPromoteSlotFromGpuRt();
    TestCpuUploadedTexVsGpuRtPredicate();
    TestRetiredEntityBitsetAndReactiveResync();
    TestDolFormatValidationAndReactiveRetire();
    TestWave0BindlessLimitsAndAnisoHelper();
    TestBindlessAnisoSyncReentrancyAndOrder();
    std::printf("[bindless-registry-test] All 17 test suites PASSED!\n");
    return 0;
}

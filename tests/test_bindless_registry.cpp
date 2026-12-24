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
    assert(!mats.Release(id1, 10u));
    assert(!mats.Release(id1, 10u));
    assert(mats.IsLive(id1));
    assert(mats.QuarantinedCount() == 0u);

    // Final release (1 -> 0): enters quarantine at tick 10, resets entry to default.
    assert(mats.Release(id1, 10u));
    assert(!mats.IsLive(id1));
    assert(mats.QuarantinedCount() == 1u);
    assert(mats.EntryAt(id1).tex_slots[kMatTexDiffuse0] == kBindlessTexFallbackWhite);

    // Cannot reuse id1 before tick 10 completes.
    assert(mats.ReclaimCompleted(9u) == 0u);
    assert(mats.Acquire(k4, newly) == kBindlessDefaultMaterialSlot && !newly);

    // At tick 10, id1 is reclaimed and reused for k4!
    assert(mats.ReclaimCompleted(10u) == 1u);
    assert(mats.TotalReclaimed() == 1u);
    const uint32_t id4 = mats.Acquire(k4, newly);
    assert(id4 == id1 && newly);

    // Dirty batch pops in ascending sorted order for contiguous vkCmdCopyBuffer coalescing.
    mats.PopDirtyBatch(16u, dirty);
    assert(!dirty.empty());
    for (size_t i = 1u; i < dirty.size(); ++i) {
        assert(dirty[i - 1u] < dirty[i]);
    }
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
    std::printf("[bindless-registry-test] All 9 test suites PASSED!\n");
    return 0;
}

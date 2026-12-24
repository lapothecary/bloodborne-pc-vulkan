// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone unit tests for GPU-Driven Tier 2 Bindless Textures & Materials pure contracts:
//   - BB_GPU_BINDLESS env parser (default Off = 0, Active = 1, DryRunAudit = 2)
//   - GpuMaterialEntry 128 B ABI layout, equality & deterministic hash
//   - BindlessSlotAllocator: fallback slots [0..3] protection, exhaustion, gpu_timeline quarantine,
//     out-of-order tick reclamation, double-retire protection
//   - BindlessSamplerTable: refcounted deduplication, quarantine only on final release, slot reuse
//   - BindlessMaterialTable: immutable default slot 0, deduplication, dirty range consumption
//   - BindlessGbufAuditStats: honest per-bucket and fallback-reason accounting

#include <cassert>
#include <cstdio>
#include <cstring>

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
    // Capacity = 8, reserved fallback slots = 4 ([0..3]), leaving 4 allocatable slots ([4..7]).
    BindlessSlotAllocator alloc(8u, kBindlessReservedTextureSlots);
    assert(alloc.Capacity() == 8u);
    assert(alloc.ReservedSlots() == 4u);
    assert(alloc.LiveCount() == 0u);
    assert(alloc.QuarantinedCount() == 0u);

    // Fallback slots 0..3 must be protected from Retire.
    for (uint32_t fb = 0u; fb < kBindlessReservedTextureSlots; ++fb) {
        assert(alloc.IsSlotReserved(fb));
        assert(!alloc.IsSlotLive(fb));
        assert(!alloc.Retire(fb, 1u));
    }
    assert(alloc.QuarantinedCount() == 0u);

    // Allocate all 4 dynamic slots [4, 5, 6, 7]; never touch [0..3].
    const uint32_t s0 = alloc.Allocate();
    const uint32_t s1 = alloc.Allocate();
    const uint32_t s2 = alloc.Allocate();
    const uint32_t s3 = alloc.Allocate();
    assert(s0 == 4u && s1 == 5u && s2 == 6u && s3 == 7u);
    assert(alloc.LiveCount() == 4u);
    assert(alloc.Allocate() == kInvalidBindlessSlot); // Full

    // Retire s0 at tick 10, s1 at tick 20. Duplicate retire must return false.
    assert(alloc.Retire(s0, 10u));
    assert(!alloc.Retire(s0, 10u)); // Duplicate retire rejected
    assert(!alloc.Retire(99u, 10u)); // Out-of-bounds rejected
    assert(alloc.Retire(s1, 20u));
    assert(alloc.LiveCount() == 2u);
    assert(alloc.QuarantinedCount() == 2u);

    // Before tick 10 completes, zero slots may be reclaimed or reallocated!
    assert(alloc.ReclaimCompleted(9u) == 0u);
    assert(alloc.Allocate() == kInvalidBindlessSlot);
    assert(alloc.QuarantinedCount() == 2u);

    // At tick 10, ONLY s0 is reclaimed; s1 (tick 20) stays safely quarantined.
    assert(alloc.ReclaimCompleted(10u) == 1u);
    assert(alloc.QuarantinedCount() == 1u);
    assert(alloc.TotalReclaimed() == 1u);
    const uint32_t reused = alloc.Allocate();
    assert(reused == s0);
    assert(alloc.LiveCount() == 3u);
    assert(alloc.Allocate() == kInvalidBindlessSlot);

    // Test out-of-order retire tick safety (retire s2 at tick 15 while s1 is at tick 20).
    assert(alloc.Retire(s2, 15u));
    assert(alloc.QuarantinedCount() == 2u);
    assert(alloc.ReclaimCompleted(16u) == 1u); // s2 reclaimed, s1 still held
    assert(alloc.QuarantinedCount() == 1u);
    assert(alloc.ReclaimCompleted(20u) == 1u); // s1 now reclaimed
    assert(alloc.QuarantinedCount() == 0u);
    assert(alloc.TotalReclaimed() == 3u);
}

static void TestSamplerDeduplicationAndQuarantine() {
    BindlessSamplerTable table(4u, kBindlessReservedSamplerSlots); // Slot 0 reserved, [1..3] dynamic

    bool newly = false;
    const uint32_t slot_a = table.Acquire(0x1111ULL, newly);
    assert(slot_a == 1u && newly);

    // Identical key deduplicates onto slot_a with refcount = 2.
    const uint32_t slot_a2 = table.Acquire(0x1111ULL, newly);
    assert(slot_a2 == slot_a && !newly);
    assert(table.LiveCount() == 1u);
    assert(table.DedupHits() == 1u);

    // First release drops refcount 2 -> 1; slot stays live and NOT quarantined.
    uint32_t retired_slot = kInvalidBindlessSlot;
    assert(!table.Release(0x1111ULL, 5u, retired_slot));
    assert(retired_slot == kInvalidBindlessSlot);
    assert(table.LiveCount() == 1u);
    assert(table.QuarantinedCount() == 0u);

    // Second release drops refcount 1 -> 0; slot enters quarantine at tick 5.
    assert(table.Release(0x1111ULL, 5u, retired_slot));
    assert(retired_slot == slot_a);
    assert(table.LiveCount() == 0u);
    assert(table.QuarantinedCount() == 1u);

    // Fill remaining slots [2, 3]; slot 1 still quarantined until tick 5 finishes.
    assert(table.Acquire(0x2222ULL, newly) == 2u && newly);
    assert(table.Acquire(0x3333ULL, newly) == 3u && newly);
    assert(table.Acquire(0x4444ULL, newly) == kInvalidBindlessSlot);

    assert(table.ReclaimCompleted(4u) == 0u);
    assert(table.ReclaimCompleted(5u) == 1u);
    assert(table.Acquire(0x4444ULL, newly) == slot_a && newly);
}

static void TestMaterialTableDeduplicationAndDirtyTracking() {
    BindlessMaterialTable mats(8u);
    assert(mats.Count() == 1u); // Default material pre-populated at slot 0

    uint32_t first = 0u, count = 0u;
    assert(mats.ConsumeDirtyRange(first, count));
    assert(first == 0u && count == 1u);
    assert(!mats.ConsumeDirtyRange(first, count));

    // Interning default material returns slot 0 without dirtying.
    const GpuMaterialEntry def = MakeDefaultGpuMaterialEntry();
    assert(mats.Intern(def) == kBindlessDefaultMaterialSlot);
    assert(mats.DedupHits() == 1u);
    assert(!mats.ConsumeDirtyRange(first, count));

    // Intern distinct materials and verify deduplication + dirty range.
    GpuMaterialEntry m1 = def;
    m1.mat_key_hash = 0xAABBCCDDu;
    m1.flags = static_cast<uint32_t>(GbufPsoBucket::Opaque1Layer) | kGpuMatFlagHasLightmap;
    const uint32_t id1 = mats.Intern(m1);
    assert(id1 == 1u);
    assert(mats.Intern(m1) == 1u);
    assert(mats.DedupHits() == 2u);

    GpuMaterialEntry m2 = def;
    m2.mat_key_hash = 0x12345678u;
    m2.flags = static_cast<uint32_t>(GbufPsoBucket::Opaque2LayerAlb) | kGpuMatFlagTwoLayer;
    const uint32_t id2 = mats.Intern(m2);
    assert(id2 == 2u);

    assert(mats.ConsumeDirtyRange(first, count));
    assert(first == 1u && count == 2u);
    assert(!mats.ConsumeDirtyRange(first, count));
}

static void TestGbufAuditStats() {
    BindlessGbufAuditStats st{};
    st.NoteSubmesh(GbufPsoBucket::Opaque1Layer, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::Opaque2LayerAlb, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::Opaque2LayerFull, GbufFallbackReason::None);
    st.NoteSubmesh(GbufPsoBucket::Fallback, GbufFallbackReason::WindOrSkin);
    assert(st.total_static_submeshes == 4u);
    assert(st.CoveredSubmeshes() == 3u);
    assert(st.CoveragePercent() == 75.0);
    assert(st.fallback_reasons[static_cast<size_t>(GbufFallbackReason::WindOrSkin)] == 1u);
}

int main() {
    TestEnvParser();
    TestMaterialEntryLayoutAndHash();
    TestSlotAllocatorQuarantineAndFallbackProtection();
    TestSamplerDeduplicationAndQuarantine();
    TestMaterialTableDeduplicationAndDirtyTracking();
    TestGbufAuditStats();
    std::printf("[bindless-registry-test] All 6 test suites PASSED!\n");
    return 0;
}

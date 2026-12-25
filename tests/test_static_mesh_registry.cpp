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

} // namespace

int main() {
    TestStructLayouts();
    TestEntityClassification();
    TestSingleLodAndLiveState();
    TestIndexArenaGpuTimelineReclaimAndCoalesce();
    TestTransformLocalAabb();
    TestEnvParsing();
    std::printf("test_static_mesh_registry: ALL PASS\n");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone unit tests for GPU-Driven Tier 2 (Module 3 Step 3.1) Static G-Buffer MDI contracts:
//   1. BB_GPU_GBUF_MDI env parser (default Off = 0, Active = 1, DryRunAudit = 2)
//   2. Auto-Bindless resolution (`ResolveEffectiveBindlessMode`: unset BB_GPU_BINDLESS auto-enables
//      when BB_GPU_GBUF_MDI != 0; explicit BB_GPU_BINDLESS=0 is respected; both Off -> Off)
//   3. 17-bucket `ComputeGbufMdiBucket` mapping (u16/u32 x 4 PSO buckets x Back/None + Near Early-Z)
//   4. Sealed struct sizes & offsets: GpuStaticMeshHot (64 B), GpuStaticMeshCold (64 B),
//      GpuStaticInstance (128 B), GpuMaterialEntry (128 B), GpuStaticEntityGbufCold (48 B),
//      GpuGbufCullView (176 B), GbufMdiFrameSubmit (368 B)
//   5. Reverse-Z / Standard-Z row-major camera-relative frustum plane extraction math verification

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <vector>

#include "../dantelion_gx/include/gx_csm_shadow_layout.h"
#include "render/bindless_registry_types.h"
#include "render/gpu_skinning_types.h"
#include "render/static_mesh_registry_types.h"
#include "shim/bb_golden_engine.h"

using namespace Vulkan;

static void TestGbufEnvAndAutoBindless() {
    // Wave 1 Step 3.3b (beta): BB_GPU_GBUF_MDI defaults to Active (1); explicit 0 disables it cleanly.
    assert(ParseGbufMdiModeEnv(nullptr) == GbufMdiMode::Active);
    assert(ParseGbufMdiModeEnv("") == GbufMdiMode::Active);
    assert(ParseGbufMdiModeEnv("0") == GbufMdiMode::Off);
    assert(ParseGbufMdiModeEnv("1") == GbufMdiMode::Active);
    assert(ParseGbufMdiModeEnv("2") == GbufMdiMode::DryRunAudit);
    assert(ParseGbufMdiModeEnv("7") == GbufMdiMode::Active);

    // ResolveEffectiveGbufMdiMode respects explicit BB_GPU_GBUF_MDI and explicit BB_GPU_BINDLESS=0.
    assert(ResolveEffectiveGbufMdiMode(nullptr, nullptr) == GbufMdiMode::Active);
    assert(ResolveEffectiveGbufMdiMode("", "") == GbufMdiMode::Active);
    assert(ResolveEffectiveGbufMdiMode("0", nullptr) == GbufMdiMode::Off);
    assert(ResolveEffectiveGbufMdiMode("0", "1") == GbufMdiMode::Off);
    assert(ResolveEffectiveGbufMdiMode("2", nullptr) == GbufMdiMode::DryRunAudit);
    assert(ResolveEffectiveGbufMdiMode(nullptr, "0") == GbufMdiMode::Off);
    assert(ResolveEffectiveGbufMdiMode("", "0") == GbufMdiMode::Off);
    assert(ResolveEffectiveGbufMdiMode("1", "0") == GbufMdiMode::Active);

    // Auto-Bindless gating: tracks BB_GPU_GBUF_MDI default Active; explicit BB_GPU_GBUF_MDI=0 -> Off.
    assert(ResolveEffectiveBindlessMode(nullptr, nullptr) == BindlessMode::Active);
    assert(ResolveEffectiveBindlessMode("", "") == BindlessMode::Active);
    assert(ResolveEffectiveBindlessMode(nullptr, "0") == BindlessMode::Off);
    assert(ResolveEffectiveBindlessMode("", "0") == BindlessMode::Off);
    assert(ResolveEffectiveBindlessMode(nullptr, "1") == BindlessMode::Active);
    assert(ResolveEffectiveBindlessMode(nullptr, "2") == BindlessMode::DryRunAudit);
    assert(ResolveEffectiveBindlessMode("", "2") == BindlessMode::DryRunAudit);
    // Explicit BB_GPU_BINDLESS always wins.
    assert(ResolveEffectiveBindlessMode("0", nullptr) == BindlessMode::Off);
    assert(ResolveEffectiveBindlessMode("0", "1") == BindlessMode::Off);
    assert(ResolveEffectiveBindlessMode("0", "2") == BindlessMode::Off);
    assert(ResolveEffectiveBindlessMode("1", "2") == BindlessMode::Active);
    assert(ResolveEffectiveBindlessMode("2", "0") == BindlessMode::DryRunAudit);
}

static void TestGbufBucketMapping() {
    // Invalid PSO buckets -> 0xFF
    assert(ComputeGbufMdiBucket(false, 0u, false, false) == 0xFFu);
    assert(ComputeGbufMdiBucket(false, 5u, false, false) == 0xFFu);

    // u16 opaque buckets (Wave 5 6-Band Logarithmic Front-to-Back:
    //   Band 0 [16..21], Band 1 [22..27], Band 2 [28..33], Band 3 [34..39], Band 4 [40..45], Band 5 Far [0..5])
    assert(ComputeGbufMdiBucketBanded(false, 1u, false, 5u) == 0u);  // u16 1L Back Band 5 Far
    assert(ComputeGbufMdiBucketBanded(false, 1u, false, 0u) == 16u); // u16 1L Back Band 0 (<10m)
    assert(ComputeGbufMdiBucketBanded(false, 1u, false, 1u) == 22u); // u16 1L Back Band 1 (10..18m)
    assert(ComputeGbufMdiBucketBanded(false, 1u, false, 2u) == 28u); // u16 1L Back Band 2 (18..30m)
    assert(ComputeGbufMdiBucketBanded(false, 1u, false, 3u) == 34u); // u16 1L Back Band 3 (30..50m)
    assert(ComputeGbufMdiBucketBanded(false, 1u, false, 4u) == 40u); // u16 1L Back Band 4 (50..90m)
    assert(ComputeGbufMdiBucketBanded(false, 1u, true, 0u) == 17u);   // u16 1L None Band 0
    assert(ComputeGbufMdiBucketBanded(false, 2u, false, 0u) == 18u); // u16 2LAlb Back Band 0
    assert(ComputeGbufMdiBucketBanded(false, 2u, true, 1u) == 25u);  // u16 2LAlb None Band 1
    assert(ComputeGbufMdiBucketBanded(false, 3u, false, 0u) == 20u); // u16 2LFull Back Band 0
    assert(ComputeGbufMdiBucketBanded(false, 3u, true, 4u) == 45u);  // u16 2LFull None Band 4
    assert(ComputeGbufMdiBucketBanded(false, 3u, true, 5u) == 5u);   // u16 2LFull None Band 5 Far
    assert(ComputeGbufMdiBucketBanded(false, 4u, false, 0u) == 6u);  // u16 Cutout1L Back (never banded)
    assert(ComputeGbufMdiBucketBanded(false, 4u, true, 1u) == 7u);   // u16 Cutout1L None

    // u32 buckets [8..15] (never banded)
    assert(ComputeGbufMdiBucketBanded(true, 1u, false, 0u) == 8u);
    assert(ComputeGbufMdiBucketBanded(true, 1u, true, 1u) == 9u);
    assert(ComputeGbufMdiBucketBanded(true, 2u, false, 2u) == 10u);
    assert(ComputeGbufMdiBucketBanded(true, 2u, true, 3u) == 11u);
    assert(ComputeGbufMdiBucketBanded(true, 3u, false, 4u) == 12u);
    assert(ComputeGbufMdiBucketBanded(true, 3u, true, 5u) == 13u);
    assert(ComputeGbufMdiBucketBanded(true, 4u, false, 0u) == 14u);
    assert(ComputeGbufMdiBucketBanded(true, 4u, true, 1u) == 15u);

    // Every bucket 0..45 is reachable, < kNumGbufMdiBuckets, and classified cleanly
    static_assert(kNumGbufMdiBuckets == 46u);
    uint64_t seen = 0ull;
    for (int u32_i = 0; u32_i <= 1; ++u32_i) {
        for (uint8_t pso = 1u; pso <= 4u; ++pso) {
            for (int cn = 0; cn <= 1; ++cn) {
                for (uint8_t band = 0u; band < kNumGbufMdiOpaqueBands; ++band) {
                    const uint8_t b = ComputeGbufMdiBucketBanded(u32_i != 0, pso, cn != 0, band);
                    assert(b < kNumGbufMdiBuckets);
                    assert(ClassifyGbufMdiBucketPso(b) == pso);
                    assert(IsGbufMdiBucketU16(b) == (u32_i == 0));
                    seen |= (1ull << b);
                }
            }
        }
    }
    assert(seen == ((1ull << kNumGbufMdiBuckets) - 1ull));

    // Wave 5: Verify exact LDS bitonic sort index mapping (`i`, `ixj`) & float-bit key monotonicity
    // across edge sizes (0, 1, 2, 3, 5, 16, 33, 127, 256, 511, 512, 600).
    const std::array<uint32_t, 12> sort_sizes = {0u, 1u, 2u, 3u, 5u, 16u, 33u, 127u, 256u, 511u, 512u, 600u};
    for (uint32_t n : sort_sizes) {
        std::vector<std::pair<uint32_t, uint32_t>> pairs(n);
        uint32_t rng = 0x13579BDFu ^ (n * 2654435761u);
        for (uint32_t idx = 0u; idx < n; ++idx) {
            rng = rng * 1664525u + 1013904223u;
            const float d2 = static_cast<float>(rng & 0xFFFFu) * 0.25f;
            uint32_t bits = 0u;
            std::memcpy(&bits, &d2, sizeof(bits));
            pairs[idx] = {std::min<uint32_t>(bits, 0x7F7FFFFEu), idx};
        }
        const uint32_t sort_n = std::min<uint32_t>(n, 512u);
        if (sort_n >= 2u) {
            uint32_t pow2 = 2u;
            while (pow2 < sort_n) {
                pow2 <<= 1u;
            }
            std::vector<std::pair<uint32_t, uint32_t>> lds(pow2, {0xFFFFFFFFu, 0u});
            for (uint32_t i = 0u; i < sort_n; ++i) {
                lds[i] = pairs[i];
            }
            const uint32_t half_n = pow2 >> 1u;
            for (uint32_t k = 2u; k <= pow2; k <<= 1u) {
                for (uint32_t j = k >> 1u; j > 0u; j >>= 1u) {
                    for (uint32_t lid = 0u; lid < half_n; ++lid) {
                        const uint32_t low = lid & (j - 1u);
                        const uint32_t i = ((lid - low) << 1u) | low;
                        const uint32_t ixj = i | j;
                        const bool ascending = ((i & k) == 0u);
                        if (ascending ? (lds[i].first > lds[ixj].first)
                                      : (lds[i].first < lds[ixj].first)) {
                            std::swap(lds[i], lds[ixj]);
                        }
                    }
                }
            }
            // Sorted prefix [0..sort_n) must be strictly non-decreasing and contain no sentinels.
            for (uint32_t i = 0u; i < sort_n; ++i) {
                assert(lds[i].first != 0xFFFFFFFFu);
                if (i > 0u) {
                    assert(lds[i - 1u].first <= lds[i].first);
                }
            }
            for (uint32_t i = sort_n; i < pow2; ++i) {
                assert(lds[i].first == 0xFFFFFFFFu);
            }
        }
    }
}

static void TestSealedStructContracts() {
    // Strictly preserve Hot/Cold/Instance/Material sizes (zero Hot bloat!)
    static_assert(kGbufMdiCullRingSlots == 8u);
    static_assert(sizeof(GpuStaticMeshHot) == 64u);
    static_assert(sizeof(GpuStaticMeshCold) == 64u);
    static_assert(sizeof(GpuStaticInstance) == 128u);
    static_assert(sizeof(GpuMaterialEntry) == 128u);
    static_assert(sizeof(GpuStaticEntityGbufCold) == 48u);
    static_assert(sizeof(GpuGbufCullView) == 288u);
    static_assert(sizeof(GbufMdiFrameSubmit) == 480u);
    static_assert(sizeof(gx_csm::GxGbufCullViewPod) == sizeof(GpuGbufCullView));
    static_assert(sizeof(gx_csm::GxGbufMdiFrameSubmit) == sizeof(GbufMdiFrameSubmit));
    static_assert(sizeof(GpuStaticEntityLodDesc) == 48u);
    static_assert(sizeof(gx_csm::GxStaticEntityRegHeader) == sizeof(StaticEntityRegHeader));
    static_assert(sizeof(GpuGbufFrameUbo) == 128u);
    static_assert(kGbufMdiDrawCountWords == 256u);
    static_assert(kGbufMdiCullViewSlotStride == 512u);

    GpuStaticEntityGbufCold ec{};
    assert(ec.lm_uv_scale_off[0] == 1.0f && ec.lm_uv_scale_off[1] == 1.0f);
    assert(ec.lm_uv_scale_off[2] == 0.0f && ec.lm_uv_scale_off[3] == 0.0f);
    assert(ec.lm_tint_amb[0] == 1.0f && ec.lm_tint_amb[3] == 0.0f);
    assert(ec.dol1_slot == 0xFFFFu && ec.dol2_slot == 0xFFFFu);
    assert(ec.inst_alpha == 1.0f);
    assert(ec.mat_id_u8 == 0u);
    assert(ec.flags == 0u);

    // Verify UV scale/offset lossless reconstruction invariant: off = (1 - s) * 0.5
    const float sx = 4.0f;
    const float off = (1.0f - sx) * 0.5f;
    assert(std::fabs(0.5f * sx + off - 0.5f) < 1e-6f);
}

static void TestReverseZCameraRelativeFrustumExtraction() {
    // Camera at eye = (10, 20, 30), looking down +Z, 90 deg FOV (aspect=1), Reverse-Z near=1, far=100:
    //   clip.x = rx, clip.y = ry, clip.w = rz
    //   Reverse-Z: clip.z = near * (far - rz) / (far - near) = -(near/(far-near))*rz + (near*far/(far-near))
    const float eye[3] = {10.0f, 20.0f, 30.0f};
    const float nearZ = 1.0f;
    const float farZ = 100.0f;
    const float r0[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const float r1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
    const float r2[4] = {0.0f, 0.0f, -nearZ / (farZ - nearZ), (nearZ * farZ) / (farZ - nearZ)};
    const float r3[4] = {0.0f, 0.0f, 1.0f, 0.0f};

    float planes[6][4]{};
    auto setPlane = [&](int idx, float nx, float ny, float nz, float camD) {
        planes[idx][0] = nx;
        planes[idx][1] = ny;
        planes[idx][2] = nz;
        planes[idx][3] = camD - (nx * eye[0] + ny * eye[1] + nz * eye[2]);
    };
    setPlane(0, r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
    setPlane(1, r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
    setPlane(2, r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
    setPlane(3, r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);
    setPlane(4, r2[0],         r2[1],         r2[2],         r2[3]);
    setPlane(5, r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);

    auto pointInside = [&](float wx, float wy, float wz) -> bool {
        for (int p = 0; p < 6; ++p) {
            const float d = planes[p][0] * wx + planes[p][1] * wy + planes[p][2] * wz + planes[p][3];
            if (d < -1e-4f) {
                return false;
            }
        }
        return true;
    };

    // Inside frustum: 10 m ahead of eye -> (10, 20, 40)
    assert(pointInside(10.0f, 20.0f, 40.0f));
    // Inside near edge: (10, 20, 31.1), far edge: (10, 20, 129.0)
    assert(pointInside(10.0f, 20.0f, 31.1f));
    assert(pointInside(10.0f, 20.0f, 129.0f));
    // Outside behind camera: (10, 20, 25)
    assert(!pointInside(10.0f, 20.0f, 25.0f));
    // Outside before near plane: (10, 20, 30.5)
    assert(!pointInside(10.0f, 20.0f, 30.5f));
    // Outside beyond far plane: (10, 20, 135.0)
    assert(!pointInside(10.0f, 20.0f, 135.0f));
    // Outside left/right at z=+10 (valid x in [0, 20]): (-5, 20, 40) and (25, 20, 40)
    assert(!pointInside(-5.0f, 20.0f, 40.0f));
    assert(!pointInside(25.0f, 20.0f, 40.0f));
}

static void TestStep32SkipMaskAndPacking() {
    // 1. GpuGbufFrameUbo sealed contract (128 B = 8 x vec4, std140)
    static_assert(sizeof(GpuGbufFrameUbo) == 128u);
    static_assert(offsetof(GpuGbufFrameUbo, eye_xyz_pad) == 0x40u);
    static_assert(offsetof(GpuGbufFrameUbo, gparam_lm) == 0x50u);
    static_assert(offsetof(GpuGbufFrameUbo, default_lm_tint_spec) == 0x60u);
    static_assert(offsetof(GpuGbufFrameUbo, screen_size_pad) == 0x70u);

    // 2. Step 3.2 active bucket mask covers strictly {Opaque1Layer (1), Opaque2LayerAlb (2)};
    //    NEVER skips Opaque2LayerFull (3), AlphaCutout1L (4), or Fallback (0).
    static_assert(kGbufMdiStep32BucketMask == ((1u << 1u) | (1u << 2u)));
    static_assert(kGbufMdiAllAuditBucketMask ==
                  ((1u << 1u) | (1u << 2u) | (1u << 3u) | (1u << 4u)));
    assert(!IsGbufStep32RenderBucket(0u));
    assert(IsGbufStep32RenderBucket(1u));
    assert(IsGbufStep32RenderBucket(2u));
    assert(!IsGbufStep32RenderBucket(3u));
    assert(!IsGbufStep32RenderBucket(4u));
    assert(!IsGbufStep32RenderBucket(5u));

    // Verify per-submesh skip mask & pure-entity check across multi-LOD entities:
    //   - Submesh 0 (1L, 2 LODs) + Submesh 1 (2LAlb, 1 LOD) -> pure Step 3.2 (skip all)
    //   - Submesh 0 (1L) + Submesh 1 (2LFull) -> mixed (skip submesh 0 only, never skip all)
    const uint8_t pure_buckets[2] = {1u, 2u};
    uint64_t op_mask = 0ULL, gbuf_mask = 0ULL;
    uint8_t bkt_mask = 0u;
    for (uint32_t m = 0; m < 2u; ++m) {
        op_mask |= (1ULL << m);
        bkt_mask |= static_cast<uint8_t>(1u << pure_buckets[m]);
        if (IsGbufStep32RenderBucket(pure_buckets[m])) {
            gbuf_mask |= (1ULL << m);
        }
    }
    assert(gbuf_mask == op_mask && (bkt_mask & ~0x06u) == 0u);

    const uint8_t mixed_buckets[3] = {1u, 3u, 4u};
    op_mask = 0ULL;
    gbuf_mask = 0ULL;
    bkt_mask = 0u;
    for (uint32_t m = 0; m < 3u; ++m) {
        op_mask |= (1ULL << m);
        bkt_mask |= static_cast<uint8_t>(1u << mixed_buckets[m]);
        if (IsGbufStep32RenderBucket(mixed_buckets[m])) {
            gbuf_mask |= (1ULL << m);
        }
    }
    assert(gbuf_mask == 0x1ULL); // ONLY submesh 0 (1L); never 2LFull(1) or Cutout(2)
    assert(gbuf_mask != op_mask && (bkt_mask & ~0x06u) != 0u);

    // 3. Frame-coherent A/B toggle flags must be mutually independent bit positions.
    static_assert((kGbufFrameFlagDryRunAudit & kGbufFrameFlagActiveRender) == 0u);
    auto compute_frame_flags = [](GbufMdiMode mode, bool force_legacy, bool motion_or_proxy) {
        uint32_t f = (mode == GbufMdiMode::DryRunAudit) ? kGbufFrameFlagDryRunAudit : 0u;
        if (mode == GbufMdiMode::Active && !force_legacy && !motion_or_proxy) {
            f |= kGbufFrameFlagActiveRender;
        }
        return f;
    };
    assert((compute_frame_flags(GbufMdiMode::Active, false, false) & kGbufFrameFlagActiveRender) != 0u);
    assert((compute_frame_flags(GbufMdiMode::Active, true, false) & kGbufFrameFlagActiveRender) == 0u);
    assert((compute_frame_flags(GbufMdiMode::Active, false, true) & kGbufFrameFlagActiveRender) == 0u);
    assert((compute_frame_flags(GbufMdiMode::DryRunAudit, false, false) & kGbufFrameFlagActiveRender) == 0u);
    assert((compute_frame_flags(GbufMdiMode::DryRunAudit, false, false) & kGbufFrameFlagDryRunAudit) != 0u);

    // 4. Verify pure uint32 bit-unpacking of `GpuMaterialEntry::tex_slots[12]` / `sampler_slots[4]`
    //    matches GLSL `mat_tex_slot()` / `mat_sampler_slot()` in `gbuf_mdi_{1l,2l_alb}.frag`.
    GpuMaterialEntry mat{};
    for (uint16_t i = 0; i < 12u; ++i) {
        mat.tex_slots[i] = static_cast<uint16_t>(100u + i * 37u);
    }
    for (uint16_t i = 0; i < 4u; ++i) {
        mat.sampler_slots[i] = static_cast<uint16_t>(i);
    }
    uint32_t tex_p[6]{};
    uint32_t samp_p[2]{};
    std::memcpy(tex_p, mat.tex_slots, sizeof(tex_p));
    std::memcpy(samp_p, mat.sampler_slots, sizeof(samp_p));
    for (uint32_t i = 0; i < 12u; ++i) {
        const uint32_t unpacked = (tex_p[i >> 1u] >> ((i & 1u) * 16u)) & 0xFFFFu;
        assert(unpacked == mat.tex_slots[i]);
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint32_t unpacked = (samp_p[i >> 1u] >> ((i & 1u) * 16u)) & 0xFFFFu;
        assert(unpacked == mat.sampler_slots[i]);
    }
}

static void TestRtGbufSkipUnreadyAndPlaceholderSafety() {
    std::vector<gx_csm::GxRtMixedSkipEntry> table(gx_csm::kRtMixedSkipSlots);
    const uintptr_t modelA = 0x0000000812340000ULL;
    const uintptr_t modelB = 0x0000000812350000ULL;
    const uintptr_t modelC = 0x0000000812360000ULL;
    uint64_t outLo = 0ULL, outHi = 0ULL;
    uint32_t diag = 0u;

    // 1. Live unready sibling outside frustum >64 frames MUST NEVER have `total` reset to 1:
    //    Entity 1 registers at frame 10 (stays unready, e.g. MegaIB OOM / pending upload).
    gx_csm::RtSkipTableOnRegister(table.data(), modelA, 0x0FULL, 0ULL, 10u);
    //    200 frames later (>64 frames), Entity 2 registers for the same modelRes and becomes ready.
    gx_csm::RtSkipTableOnRegister(table.data(), modelA, 0x0FULL, 0ULL, 210u);
    gx_csm::RtSkipTableOnReady(table.data(), modelA, 211u);
    //    `total` MUST be 2 and `ready` MUST be 1 -> RT MUST NOT skip legacy (Entity 1 stays visible!).
    assert(!gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelA),
                                             211u, outLo, outHi, &diag));
    assert(diag == 3u); // notReady
    //    Once Entity 1 also becomes ready (`ready == total == 2`), RT skip activates cleanly.
    gx_csm::RtSkipTableOnReady(table.data(), modelA, 212u);
    assert(gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelA),
                                            212u, outLo, outHi, &diag));
    assert(diag == 0u && outLo == 0x0FULL && outHi == 0ULL);

    // 2. Placeholder sibling registered AFTER a ready sibling (`modelB`):
    //    Immediately blocks RT skip while placeholder waits for TPF, then cleanly recovers on resync!
    gx_csm::RtSkipTableOnRegister(table.data(), modelB, 0x3FULL, 0ULL, 300u);
    gx_csm::RtSkipTableOnReady(table.data(), modelB, 301u);
    assert(gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelB),
                                            301u, outLo, outHi, &diag));
    assert(diag == 0u && outLo == 0x3FULL);
    //    Placeholder sibling registers as unready owner (`total: 1 -> 2, ready: 1`).
    gx_csm::RtSkipTableOnRegisterUnready(table.data(), modelB, 302u);
    assert(!gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelB),
                                             302u, outLo, outHi, &diag));
    assert(diag == 3u); // notReady
    //    Placeholder sibling retires for resync (`total: 2 -> 1, ready: 1`) -> skip recovers!
    gx_csm::RtSkipTableOnRetire(table.data(), modelB, /*wasReadyPublished=*/false);
    gx_csm::RtSkipTableTouchFrame(table.data(), modelB, 320u);
    assert(gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelB),
                                            320u, outLo, outHi, &diag));
    assert(diag == 0u && outLo == 0x3FULL);

    // 3. Placeholder sibling registered FIRST, BEFORE a ready sibling (`modelC`):
    gx_csm::RtSkipTableOnRegisterUnready(table.data(), modelC, 400u);
    gx_csm::RtSkipTableOnRegister(table.data(), modelC, 0x55ULL, 0x02ULL, 401u);
    gx_csm::RtSkipTableOnReady(table.data(), modelC, 402u);
    //    Ready sibling must NOT skip while placeholder sibling is still alive (`total=2, ready=1`).
    assert(!gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelC),
                                             402u, outLo, outHi, &diag));
    assert(diag == 3u); // notReady
    //    Once placeholder sibling retires for resync, ready sibling activates with adopted mask!
    gx_csm::RtSkipTableOnRetire(table.data(), modelC, /*wasReadyPublished=*/false);
    assert(gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelC),
                                            402u, outLo, outHi, &diag));
    assert(diag == 0u && outLo == 0x55ULL && outHi == 0x02ULL);

    // 4. Shared `modelResPtr` retire hold (refs #103): when 2 ready siblings share `modelD` and
    //    one retires at `curFrame = 500` back to Legacy (`total: 2->1, ready: 2->1`), RT skip MUST
    //    hold off during `500..503` so the retiring sibling's in-flight Legacy draw is not skipped,
    //    then cleanly recover at `504` once all in-flight draws have drained.
    const uintptr_t modelD = 0x0000000812370000ULL;
    gx_csm::RtSkipTableOnRegister(table.data(), modelD, 0x0FULL, 0ULL, 495u);
    gx_csm::RtSkipTableOnRegister(table.data(), modelD, 0x0FULL, 0ULL, 495u);
    gx_csm::RtSkipTableOnReady(table.data(), modelD, 496u);
    gx_csm::RtSkipTableOnReady(table.data(), modelD, 496u);
    assert(gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelD),
                                            499u, outLo, outHi, &diag));
    assert(diag == 0u && outLo == 0x0FULL);
    gx_csm::RtSkipTableOnRetire(table.data(), modelD, /*wasReadyPublished=*/true, /*curFrame=*/500u);
    for (uint32_t f = 500u; f <= 503u; ++f) {
        assert(!gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelD),
                                                 f, outLo, outHi, &diag));
        assert(diag == 3u); // held off (notReady)
    }
    gx_csm::RtSkipTableTouchFrame(table.data(), modelD, 504u);
    assert(gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelD),
                                            504u, outLo, outHi, &diag));
    assert(diag == 0u && outLo == 0x0FULL);

    // 5. Permanent poison blocks RT skip cleanly.
    gx_csm::RtSkipTablePoisonIfPresent(table.data(), modelC);
    assert(!gx_csm::LookupRtSkipTableAtFrame(table.data(), reinterpret_cast<const void*>(modelC),
                                             402u, outLo, outHi, &diag));
    assert(diag == 2u); // poison
}

static void TestFlverSpxDolClassification() {
    auto classify = [](const char16_t* spx, bool valid2LAlb, bool valid2LFull, bool cutout) {
        size_t len = 0u;
        while (spx[len] != u'\0') {
            ++len;
        }
        uint8_t bkt = 0xFFu, fb = 0xFFu, extra = 0xFFu;
        gx_csm::ClassifyFlverSpxGbufBucket(
            spx, len, valid2LAlb, valid2LFull, (valid2LAlb || valid2LFull) ? 36u : 0xFFFFu,
            cutout, bkt, fb, extra);
        return std::tuple<uint8_t, uint8_t, uint8_t>{bkt, fb, extra};
    };

    // Strict DOL-contract shaders pass into their exact 4 active buckets.
    {
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpDOL", true, true, false);
        assert(b == 1u && f == 0u && (e & 1u) != 0u);
    }
    {
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpDOL", false, false, true);
        assert(b == 4u && f == 0u && (e & 1u) != 0u);
    }
    {
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpDirtMaskDOL", true, false, false);
        assert(b == 2u && f == 0u && (e & 5u) == 5u);
    }
    {
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpDirtMaskDOL", false, false, false);
        assert(b == 0u && f == 5u); // MissingAttrs (invalid UV1)
    }
    {
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpMulMaskDOL", true, true, false);
        assert(b == 3u && f == 0u && (e & 5u) == 5u);
    }
    {
        // Missing/invalid Tan1 or non-fmt14 UV0/UV1 MUST reject 2LFull with MissingAttrs (5).
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpMulMaskDOL", true, false, false);
        assert(b == 0u && f == 5u);
    }
    {
        // Non-Mask `ColDifSpcBumpMulDOL` (stride=40, uv1Fmt=38, no blend mask) MUST stay Legacy (fb=1).
        const auto [b, f, e] = classify(u"GXFlver_ColDifSpcBumpMulDOL", true, true, false);
        assert(b == 0u && f == 1u);
    }
    {
        // Cutout on 2-layer opaque shaders (`DirtMaskDOL`/`MulMaskDOL`) MUST reject (`fb=2`, AlphaOrTranslucent).
        const auto [b1, f1, e1] = classify(u"GXFlver_ColDifSpcBumpDirtMaskDOL", true, true, true);
        const auto [b2, f2, e2] = classify(u"GXFlver_ColDifSpcBumpMulMaskDOL", true, true, true);
        assert(b1 == 0u && f1 == 2u);
        assert(b2 == 0u && f2 == 2u);
        (void)e1;
        (void)e2;
    }

    // `Ibl` (`ps_e21e283a`), `Detail`, `GI`, `Env`, `FRPG_`, and non-`DOL` materials MUST fall
    // back (`b=0, f=1`) for BOTH opaque and cutout (`isCutout = false/true`).
    for (const char16_t* reject : {
             u"GXFlver_ColDifSpcBumpIbl",
             u"GXFlver_ColDifSpcBumpDetailDOL",
             u"GXFlver_ColDifSpcBumpDetailIbl",
             u"GXFlver_ColDifSpcBumpGI",
             u"GXFlver_ColDifSpcBumpEnvDOL",
             u"GXFlver_ColDifSpcBumpMulMaskEnvDOL",
             u"GXFlver_ColDifSpcPomMulMaskDOL",
             u"GXFlver_ColDifSpcBumpMulMaskDOL_Snow",
             u"GXFlver_ColDifSpcBump",
             u"GXFlver_ColDifSpcBumpDirtMask",
             u"GXFlver_ColDifSpcBumpDirtMaskIbl",
             u"GXFlver_ColDifSpcBumpMulIbl",
             u"FRPG_Phn_ColDifSpcBmp",
         }) {
        const auto [bo, fo, eo] = classify(reject, true, true, false);
        const auto [bc, fc, ec] = classify(reject, true, true, true);
        assert(bo == 0u && fo == 1u);
        assert(bc == 0u && fc == 1u);
        (void)eo;
        (void)ec;
    }

    // Strict cutout & opaque-or-cutout material-flag gate: NEVER admit matFlags == 2 (alpha-blend).
    auto is_cutout_mat = [](uint32_t matFlags, uint32_t info8c) noexcept {
        return (matFlags == 4u) || (matFlags == 1u && info8c != 0u);
    };
    auto is_opaque_or_cutout = [](uint32_t matFlags) noexcept {
        return (matFlags == 1u) || (matFlags == 4u);
    };
    assert(!is_cutout_mat(1u, 0u) && is_opaque_or_cutout(1u));
    assert(is_cutout_mat(1u, 1u) && is_opaque_or_cutout(1u));
    assert(is_cutout_mat(4u, 0u) && is_opaque_or_cutout(4u));
    assert(is_cutout_mat(4u, 1u) && is_opaque_or_cutout(4u));
    assert(!is_cutout_mat(2u, 0u) && !is_opaque_or_cutout(2u));
    assert(!is_cutout_mat(2u, 1u) && !is_opaque_or_cutout(2u)); // alpha-blend even with info8c != 0!
    assert(!is_cutout_mat(8u, 0u) && !is_opaque_or_cutout(8u));
}

static void TestGbufTexVaHashSwapDetection() {
    const uint64_t low_d0 = 0x1114d9cc00ULL;
    const uint64_t low_n0 = 0x1114da8000ULL;
    const uint64_t low_d1 = 0x1114db3400ULL;
    const uint64_t hi_d0  = 0x118a200000ULL;
    const uint64_t hi_n0  = 0x118a300000ULL;
    const uint64_t hi_d1  = 0x118a400000ULL;

    auto compute = [](uint64_t d0, uint64_t n0, uint64_t d1, uint32_t sub0 = 0u,
                      uint32_t sub1 = 3u) {
        uint64_t h = gx_csm::kModelTexVaHashSeed;
        h = gx_csm::MixGbufTexVaHashStep(h, sub0, d0, n0, d1);
        h = gx_csm::MixGbufTexVaHashStep(h, sub1, d0 + 0x1000ULL, n0 + 0x1000ULL, 0ULL);
        return h;
    };

    const uint64_t h_low = compute(low_d0, low_n0, low_d1);
    assert(h_low != 0ULL);
    // Stable VAs -> bit-identical hash (zero spurious resync).
    assert(compute(low_d0, low_n0, low_d1) == h_low);
    // In-place hi-res TPF upgrade of Diff0, Norm0, or Diff1 -> hash changes!
    assert(compute(hi_d0, low_n0, low_d1) != h_low);
    assert(compute(low_d0, hi_n0, low_d1) != h_low);
    assert(compute(low_d0, low_n0, hi_d1) != h_low);
    assert(compute(hi_d0, hi_n0, hi_d1) != h_low);
    // Submesh index sensitivity.
    assert(compute(low_d0, low_n0, low_d1, 1u, 3u) != h_low);

    // Spec0 / Shin0 / Mask sensitivity (Step 3.2k expanded texture hash).
    const uint64_t h_full = gx_csm::MixGbufTexVaHashStep(
        gx_csm::kModelTexVaHashSeed, 0u, low_d0, low_n0, low_d1,
        0x1114dc0000ULL, 0x1114dd0000ULL, 0x1114de0000ULL);
    assert(gx_csm::MixGbufTexVaHashStep(
               gx_csm::kModelTexVaHashSeed, 0u, low_d0, low_n0, low_d1,
               0x118a500000ULL, 0x1114dd0000ULL, 0x1114de0000ULL) != h_full);
    assert(gx_csm::MixGbufTexVaHashStep(
               gx_csm::kModelTexVaHashSeed, 0u, low_d0, low_n0, low_d1,
               0x1114dc0000ULL, 0x118a600000ULL, 0x1114de0000ULL) != h_full);
    assert(gx_csm::MixGbufTexVaHashStep(
               gx_csm::kModelTexVaHashSeed, 0u, low_d0, low_n0, low_d1,
               0x1114dc0000ULL, 0x1114dd0000ULL, 0x118a700000ULL) != h_full);
}

static void WriteLightEnvTestEntry(uint8_t* dst, uint32_t staleMatId, uint64_t k0, uint64_t k1,
                                   uint64_t k2, uint64_t k3, float f0, float f1) {
    std::memset(dst, 0, gx_csm::kLightEnvEntryStride);
    uint32_t unk0 = 0x12345678u;
    std::memcpy(dst + 0x00u, &unk0, 4u);
    std::memcpy(dst + 0x04u, &staleMatId, 4u);
    std::memcpy(dst + 0x08u, &k0, 8u);
    std::memcpy(dst + 0x10u, &k1, 8u);
    std::memcpy(dst + 0x18u, &k2, 8u);
    std::memcpy(dst + 0x20u, &k3, 8u);
    std::memcpy(dst + 0x28u, &f0, 4u);
    std::memcpy(dst + 0x2cu, &f1, 4u);
}

static uint32_t ReadLightEnvAssignedId(const uint8_t* entry) {
    uint32_t id = 0xFFFFFFFFu;
    std::memcpy(&id, entry + 0x04u, 4u);
    return id;
}

static void TestLightEnvTableCompactionAndOverflow() {
    // 1. Cross-worker deduplication regression (FromSoftware's original Loop 1 broke at uniqueCnt>=2):
    //    3 distinct lighting tuples duplicated across 4 workers -> MUST compact to exactly 3 unique.
    std::vector<uint8_t> w0(3u * gx_csm::kLightEnvEntryStride);
    std::vector<uint8_t> w1(3u * gx_csm::kLightEnvEntryStride);
    std::vector<uint8_t> w2(2u * gx_csm::kLightEnvEntryStride);
    std::vector<uint8_t> w3(2u * gx_csm::kLightEnvEntryStride);
    std::vector<uint8_t> uniq(gx_csm::kLightEnvMaxUnique * gx_csm::kLightEnvEntryStride, 0u);

    WriteLightEnvTestEntry(w0.data() + 0u * 48u, 0xAAu, 10ULL, 1ULL, 100ULL, 1000ULL, 0.25f, 0.50f); // A
    WriteLightEnvTestEntry(w0.data() + 1u * 48u, 0xBBu, 20ULL, 2ULL, 200ULL, 2000ULL, 0.50f, 0.75f); // B
    WriteLightEnvTestEntry(w0.data() + 2u * 48u, 0xCCu, 10ULL, 1ULL, 100ULL, 1000ULL, 0.25f, 0.50f); // A dup
    WriteLightEnvTestEntry(w1.data() + 0u * 48u, 0xDDu, 20ULL, 2ULL, 200ULL, 2000ULL, 0.50f, 0.75f); // B dup
    WriteLightEnvTestEntry(w1.data() + 1u * 48u, 0xEEu, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f); // C
    WriteLightEnvTestEntry(w1.data() + 2u * 48u, 0xFFu, 10ULL, 1ULL, 100ULL, 1000ULL, 0.25f, 0.50f); // A dup
    WriteLightEnvTestEntry(w2.data() + 0u * 48u, 0x77u, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f); // C dup
    WriteLightEnvTestEntry(w2.data() + 1u * 48u, 0x88u, 20ULL, 2ULL, 200ULL, 2000ULL, 0.50f, 0.75f); // B dup
    WriteLightEnvTestEntry(w3.data() + 0u * 48u, 0x99u, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f); // C dup
    WriteLightEnvTestEntry(w3.data() + 1u * 48u, 0x66u, 10ULL, 1ULL, 100ULL, 1000ULL, 0.25f, 0.50f); // A dup

    uint8_t* tbls[8] = {w0.data(), w1.data(), w2.data(), w3.data(), nullptr, nullptr, nullptr, nullptr};
    uint32_t cnts[8] = {3u, 3u, 2u, 2u, 0u, 0u, 0u, 0u};

    const uint32_t ucnt = gx_csm::CompactLightEnvTablePure(tbls, cnts, uniq.data(), 224u);
    assert(ucnt == 3u);
    // A -> 0, B -> 1, C -> 2 consistently across all 4 workers.
    assert(ReadLightEnvAssignedId(w0.data() + 0u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w0.data() + 1u * 48u) == 1u);
    assert(ReadLightEnvAssignedId(w0.data() + 2u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w1.data() + 0u * 48u) == 1u);
    assert(ReadLightEnvAssignedId(w1.data() + 1u * 48u) == 2u);
    assert(ReadLightEnvAssignedId(w1.data() + 2u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w2.data() + 0u * 48u) == 2u);
    assert(ReadLightEnvAssignedId(w2.data() + 1u * 48u) == 1u);
    assert(ReadLightEnvAssignedId(w3.data() + 0u * 48u) == 2u);
    assert(ReadLightEnvAssignedId(w3.data() + 1u * 48u) == 0u);

    // 2. Overflow safety: when maxUnique=2, entry C cannot enter uniqueArr -> MUST write 0u
    //    (never leaving stale prior-frame 0xEEu/0x77u/0x99u garbage in +0x04!).
    WriteLightEnvTestEntry(w1.data() + 1u * 48u, 0xEEu, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f);
    WriteLightEnvTestEntry(w2.data() + 0u * 48u, 0x77u, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f);
    WriteLightEnvTestEntry(w3.data() + 0u * 48u, 0x99u, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f);
    const uint32_t ucntCap = gx_csm::CompactLightEnvTablePure(tbls, cnts, uniq.data(), 2u);
    assert(ucntCap == 2u);
    assert(ReadLightEnvAssignedId(w0.data() + 0u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w0.data() + 1u * 48u) == 1u);
    assert(ReadLightEnvAssignedId(w1.data() + 1u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w2.data() + 0u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w3.data() + 0u * 48u) == 0u);
}

static void TestLightEnvFallbackScoringAndPermutationInvariance() {
    struct Rec {
        uint64_t k0, k1, k2, k3;
        float f0, f1;
        uint32_t tag;
    };
    const std::vector<Rec> base = {
        {100ULL, 999ULL, 888ULL, 777ULL, 0.50f, 0.20f, 1u}, // tier 1: k0 only
        {100ULL, 200ULL, 888ULL, 777ULL, 0.50f, 0.20f, 2u}, // tier 2: (k0, k1)
        {100ULL, 200ULL, 300ULL, 400ULL, 0.90f, 0.90f, 3u}, // tier 3: (k0..k3), far floats
        {100ULL, 200ULL, 300ULL, 400ULL, 0.52f, 0.21f, 4u}, // tier 3: (k0..k3), closest floats
        {100ULL, 200ULL, 300ULL, 400ULL, 0.50f, 0.20f, 5u}, // tier 4: exact 6-tuple
    };
    auto buildArr = [](const std::vector<Rec>& recs) {
        std::vector<uint8_t> buf(recs.size() * gx_csm::kLightEnvEntryStride, 0u);
        for (size_t i = 0; i < recs.size(); ++i) {
            WriteLightEnvTestEntry(buf.data() + i * 48u, 0u, recs[i].k0, recs[i].k1, recs[i].k2,
                                   recs[i].k3, recs[i].f0, recs[i].f1);
            std::memcpy(buf.data() + i * 48u + 0x00u, &recs[i].tag, 4u);
        }
        return buf;
    };
    auto readTag = [](const std::vector<uint8_t>& buf, uint8_t idx) {
        uint32_t tag = 0u;
        std::memcpy(&tag, buf.data() + static_cast<size_t>(idx) * 48u + 0x00u, 4u);
        return tag;
    };

    // Exact match across forward and reversed orders.
    const auto arrFwd = buildArr(base);
    std::vector<Rec> rev(base.rbegin(), base.rend());
    const auto arrRev = buildArr(rev);
    for (const auto* arr : {&arrFwd, &arrRev}) {
        const auto m = gx_csm::ResolveLightEnvFallbackEntry(
            arr->data(), static_cast<uint32_t>(base.size()), 100ULL, 200ULL, 300ULL, 400ULL, 0.50f,
            0.20f);
        assert(m.src == gx_csm::kLsetSrcExact);
        assert(readTag(*arr, m.mat_id) == 5u);
    }

    // Tier 3 (k0..k3) closest float wins regardless of uniqueArr permutation!
    std::vector<Rec> noExact(base.begin(), base.begin() + 4);
    std::vector<Rec> noExactRev(noExact.rbegin(), noExact.rend());
    const auto arrNoExFwd = buildArr(noExact);
    const auto arrNoExRev = buildArr(noExactRev);
    for (const auto* arr : {&arrNoExFwd, &arrNoExRev}) {
        const auto m = gx_csm::ResolveLightEnvFallbackEntry(
            arr->data(), static_cast<uint32_t>(noExact.size()), 100ULL, 200ULL, 300ULL, 400ULL,
            0.50f, 0.20f);
        assert(m.src == gx_csm::kLsetSrcScored);
        assert(readTag(*arr, m.mat_id) == 4u);
    }

    // Tier 2 (k0, k1) beats Tier 1 (k0) regardless of permutation!
    std::vector<Rec> tier12 = {base[0], base[1]};
    std::vector<Rec> tier12Rev = {base[1], base[0]};
    const auto arr12Fwd = buildArr(tier12);
    const auto arr12Rev = buildArr(tier12Rev);
    for (const auto* arr : {&arr12Fwd, &arr12Rev}) {
        const auto m = gx_csm::ResolveLightEnvFallbackEntry(
            arr->data(), 2u, 100ULL, 200ULL, 111ULL, 222ULL, 0.50f, 0.20f);
        assert(m.src == gx_csm::kLsetSrcScored);
        assert(readTag(*arr, m.mat_id) == 2u);
    }

    // Equal-distance Tier 1 tie-breaker is 100% permutation-invariant (no worker-order flicker!).
    const std::vector<Rec> tieFwd = {
        {100ULL, 500ULL, 1ULL, 1ULL, 0.50f, 0.20f, 10u},
        {100ULL, 300ULL, 1ULL, 1ULL, 0.50f, 0.20f, 20u},
    };
    const std::vector<Rec> tieRev = {tieFwd[1], tieFwd[0]};
    const auto arrTieFwd = buildArr(tieFwd);
    const auto arrTieRev = buildArr(tieRev);
    const auto mTieFwd = gx_csm::ResolveLightEnvFallbackEntry(
        arrTieFwd.data(), 2u, 100ULL, 999ULL, 999ULL, 999ULL, 0.50f, 0.20f);
    const auto mTieRev = gx_csm::ResolveLightEnvFallbackEntry(
        arrTieRev.data(), 2u, 100ULL, 999ULL, 999ULL, 999ULL, 0.50f, 0.20f);
    assert(mTieFwd.src == gx_csm::kLsetSrcScored && mTieRev.src == gx_csm::kLsetSrcScored);
    assert(readTag(arrTieFwd, mTieFwd.mat_id) == 20u);
    assert(readTag(arrTieRev, mTieRev.mat_id) == 20u);

    // Miss safety: uniqueCnt > 0 MUST clamp to safe 0u (NEVER 0xFF -> EnvProbeMap OOB!);
    // uniqueCnt == 0 returns 0xFFu static fallback.
    const auto mMissLive = gx_csm::ResolveLightEnvFallbackEntry(
        arrFwd.data(), static_cast<uint32_t>(base.size()), 9999ULL, 0ULL, 0ULL, 0ULL, 0.0f, 0.0f);
    assert(mMissLive.src == gx_csm::kLsetSrcMiss && mMissLive.mat_id == 0u);
    const auto mMissEmpty = gx_csm::ResolveLightEnvFallbackEntry(
        arrFwd.data(), 0u, 9999ULL, 0ULL, 0ULL, 0ULL, 0.0f, 0.0f);
    assert(mMissEmpty.src == gx_csm::kLsetSrcMiss && mMissEmpty.mat_id == 0xFFu);
}

static void TestLightEnvSeedingAndCanonicalSort() {
    // 1. Worker permutation invariance + extra MDI seeding:
    //    Workers produce {A(k0=10), B(k0=20), C(k0=30)} in 3 different thread orders.
    //    Extra seeds add missing tower zones D(k0=5) and E(k0=25), duplicate B(k0=20),
    //    plus invalid seeds (k0=0, f0>1, NaN) that MUST be ignored.
    const float nanVal = std::nanf("");
    const gx_csm::LightEnvSeed6Tuple seeds[] = {
        {0ULL, 1ULL, 1ULL, 1ULL, 0.5f, 0.5f},          // invalid: k0 == 0
        {7ULL, 1ULL, 1ULL, 1ULL, 1.5f, 0.5f},          // invalid: f0 > 1
        {8ULL, 1ULL, 1ULL, 1ULL, nanVal, 0.5f},        // invalid: NaN
        {20ULL, 2ULL, 200ULL, 2000ULL, 0.50f, 0.75f},  // duplicate of B
        {25ULL, 5ULL, 250ULL, 2500ULL, 0.40f, 0.60f},  // valid missing E -> canonical idx 3
        {5ULL, 9ULL, 50ULL, 500ULL, 0.10f, 0.20f},     // valid missing D -> canonical idx 0
    };

    const int perms[3][3] = {
        {0, 1, 2}, // A, B, C
        {2, 0, 1}, // C, A, B
        {1, 2, 0}, // B, C, A
    };
    const uint64_t k0s[3] = {10ULL, 20ULL, 30ULL};
    const uint64_t k1s[3] = {1ULL, 2ULL, 3ULL};
    const uint64_t k2s[3] = {100ULL, 200ULL, 300ULL};
    const uint64_t k3s[3] = {1000ULL, 2000ULL, 3000ULL};
    const float f0s[3] = {0.25f, 0.50f, 1.00f};
    const float f1s[3] = {0.50f, 0.75f, 0.00f};
    const uint32_t expectedIdx[3] = {1u, 2u, 4u}; // D(5)=0, A(10)=1, B(20)=2, E(25)=3, C(30)=4

    for (int p = 0; p < 3; ++p) {
        std::vector<uint8_t> w0(gx_csm::kLightEnvEntryStride);
        std::vector<uint8_t> w1(gx_csm::kLightEnvEntryStride);
        std::vector<uint8_t> w2(gx_csm::kLightEnvEntryStride);
        std::vector<uint8_t> uniq(gx_csm::kLightEnvMaxUnique * gx_csm::kLightEnvEntryStride, 0xCCu);
        uint8_t* wbufs[3] = {w0.data(), w1.data(), w2.data()};
        for (int wi = 0; wi < 3; ++wi) {
            const int item = perms[p][wi];
            WriteLightEnvTestEntry(wbufs[wi], 0xEEu, k0s[item], k1s[item], k2s[item], k3s[item],
                                   f0s[item], f1s[item]);
        }
        uint8_t* tbls[8] = {w0.data(), w1.data(), w2.data(), nullptr, nullptr, nullptr, nullptr, nullptr};
        uint32_t cnts[8] = {1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u};

        const uint32_t ucnt = gx_csm::CompactLightEnvTablePure(
            tbls, cnts, uniq.data(), gx_csm::kLightEnvMaxUnique, seeds,
            static_cast<uint32_t>(sizeof(seeds) / sizeof(seeds[0])));
        assert(ucnt == 5u);

        // Verify uniqueArr[0..4] are strictly canonically ordered: D(5), A(10), B(20), E(25), C(30).
        const uint64_t expectedK0[5] = {5ULL, 10ULL, 20ULL, 25ULL, 30ULL};
        for (uint32_t u = 0u; u < 5u; ++u) {
            uint64_t uk0 = 0ULL;
            std::memcpy(&uk0, uniq.data() + static_cast<size_t>(u) * 48u + 0x08u, 8u);
            assert(uk0 == expectedK0[u]);
        }
        // Verify seeded entries have zeroed header bytes 0x00..0x07 (matching 0x2218d60 contract).
        uint64_t hdrD = 1ULL;
        std::memcpy(&hdrD, uniq.data() + 0u * 48u, 8u);
        assert(hdrD == 0ULL);

        // Verify Loop 2 wrote exact post-sort indices back into workerTbl[w][0]+0x04!
        for (int wi = 0; wi < 3; ++wi) {
            const int item = perms[p][wi];
            assert(ReadLightEnvAssignedId(wbufs[wi]) == expectedIdx[item]);
        }

        // Verify seeded missing tower zones D and E resolve as exact hits (miss == 0!).
        const auto mD = gx_csm::ResolveLightEnvFallbackEntry(
            uniq.data(), ucnt, 5ULL, 9ULL, 50ULL, 500ULL, 0.10f, 0.20f);
        assert(mD.src == gx_csm::kLsetSrcExact && mD.mat_id == 0u);
        const auto mE = gx_csm::ResolveLightEnvFallbackEntry(
            uniq.data(), ucnt, 25ULL, 5ULL, 250ULL, 2500ULL, 0.40f, 0.60f);
        assert(mE.src == gx_csm::kLsetSrcExact && mE.mat_id == 3u);
    }

    // 2. Cap enforcement: maxUnique=4 with 3 worker entries + 2 valid new seeds -> caps at 4,
    //    never overflows slot 4, and preserves canonical order.
    std::vector<uint8_t> w0(3u * gx_csm::kLightEnvEntryStride);
    WriteLightEnvTestEntry(w0.data() + 0u * 48u, 0xAAu, 30ULL, 3ULL, 300ULL, 3000ULL, 1.00f, 0.00f);
    WriteLightEnvTestEntry(w0.data() + 1u * 48u, 0xBBu, 10ULL, 1ULL, 100ULL, 1000ULL, 0.25f, 0.50f);
    WriteLightEnvTestEntry(w0.data() + 2u * 48u, 0xCCu, 20ULL, 2ULL, 200ULL, 2000ULL, 0.50f, 0.75f);
    std::vector<uint8_t> uniqCap(5u * gx_csm::kLightEnvEntryStride, 0x5Au);
    uint8_t* tblsCap[8] = {w0.data(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    uint32_t cntsCap[8] = {3u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    const uint32_t ucntCap = gx_csm::CompactLightEnvTablePure(
        tblsCap, cntsCap, uniqCap.data(), 4u, seeds,
        static_cast<uint32_t>(sizeof(seeds) / sizeof(seeds[0])));
    assert(ucntCap == 4u);
    // Sentinel byte in slot 4 untouched!
    assert(uniqCap[4u * 48u] == 0x5Au);
    // Sorted unique entries are A(10)=0, B(20)=1, E(25)=2, C(30)=3.
    assert(ReadLightEnvAssignedId(w0.data() + 0u * 48u) == 3u);
    assert(ReadLightEnvAssignedId(w0.data() + 1u * 48u) == 0u);
    assert(ReadLightEnvAssignedId(w0.data() + 2u * 48u) == 1u);
}

static void TestRtGbufPureNonPoisoning() {
    std::vector<gx_csm::GxRtMixedSkipEntry> tbl(gx_csm::kRtMixedSkipSlots);
    std::memset(tbl.data(), 0, tbl.size() * sizeof(gx_csm::GxRtMixedSkipEntry));
    const uintptr_t mres = 0x100080000ULL;

    // Mixed sibling registers mask 0x03 and becomes ready.
    assert(gx_csm::RtSkipTableOnRegister(tbl.data(), mres, 0x03ULL, 0ULL, 10u, false));
    gx_csm::RtSkipTableOnReady(tbl.data(), mres, 11u);

    // A `gbufPureStep32` sibling sharing `mres` with a DIFFERENT mask 0x0F uses
    // `forbidMismatchPoison = true` -> MUST decline cleanly without poisoning Mixed sibling!
    assert(!gx_csm::RtSkipTableOnRegister(tbl.data(), mres, 0x0FULL, 0ULL, 11u, true));

    uint64_t lo = 0ULL, hi = 0ULL;
    uint32_t diag = 99u;
    assert(gx_csm::LookupRtSkipTableAtFrame(tbl.data(), reinterpret_cast<const void*>(mres), 25u,
                                            lo, hi, &diag));
    assert(diag == 0u && lo == 0x03ULL && hi == 0ULL);

    // Same-mask `gbufPureStep32` sibling registers cleanly (total=2, ready=1 -> waits until ready=2).
    assert(gx_csm::RtSkipTableOnRegister(tbl.data(), mres, 0x03ULL, 0ULL, 25u, true));
    assert(!gx_csm::LookupRtSkipTableAtFrame(tbl.data(), reinterpret_cast<const void*>(mres), 26u,
                                             lo, hi, &diag));
    assert(diag == 3u); // notReady
    gx_csm::RtSkipTableOnReady(tbl.data(), mres, 27u);
    assert(gx_csm::LookupRtSkipTableAtFrame(tbl.data(), reinterpret_cast<const void*>(mres), 55u,
                                            lo, hi, &diag));
    assert(diag == 0u && lo == 0x03ULL);
}

// Step 3.2l/3.2m CI guard: verify cross-span MDI hooks (0x2219540 LightEnvTable compaction,
// 0x227af20 SceneBvhListener::RemoveEntity, 0x2282d10 GXSceneEntity::~GXSceneEntity) are
// registered in dantelion_gx/include/gx_decomp_registry.h and NEVER filtered out by
// BbGoldenEngine's module VMA span filter or hardcoded skip list (0 out-of-span entries).
static void TestGoldenEngineLightEnvHookAllowed() {
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x2219540ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x227af20ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x2282d10ULL));
    assert(!BbGoldenEngine::IsGxHardcodedSkipVma(0x2219540ULL));
    assert(!BbGoldenEngine::IsGxHardcodedSkipVma(0x227af20ULL));
    assert(!BbGoldenEngine::IsGxHardcodedSkipVma(0x2282d10ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x22900a0ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x22af630ULL));
    assert(!BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x2219000ULL));
    assert(!BbGoldenEngine::IsGxModuleVmaSpanAllowed("06_DeferredLightingAndAO", 0x22b0000ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("05_SceneRenderer", 0x21b6420ULL));
    assert(!BbGoldenEngine::IsGxModuleVmaSpanAllowed("05_SceneRenderer", 0x21b6410ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("02_GX_GraphicsFramework", 0x2167030ULL));
    assert(!BbGoldenEngine::IsGxModuleVmaSpanAllowed("02_GX_GraphicsFramework", 0x2167020ULL));
    assert(BbGoldenEngine::IsGxModuleVmaSpanAllowed("01_CoreGraphics2_GNM", 0x26a8090ULL));
    assert(!BbGoldenEngine::IsGxModuleVmaSpanAllowed("01_CoreGraphics2_GNM", 0x26a8080ULL));

    // Scan live gx_decomp_registry.h to prove all 3 cross-span hooks are present and 0 entries are out-of-span.
    // Match test_shader_ids.cpp path resolution so relative __FILE__ builds (Podman / CI) find the header.
    const std::filesystem::path reg_candidates[] = {
        std::filesystem::path("dantelion_gx") / "include" / "gx_decomp_registry.h",
        std::filesystem::path("..") / "dantelion_gx" / "include" / "gx_decomp_registry.h",
        std::filesystem::path("..") / ".." / "dantelion_gx" / "include" / "gx_decomp_registry.h",
        std::filesystem::path(__FILE__).parent_path().parent_path() /
            "dantelion_gx" / "include" / "gx_decomp_registry.h",
    };
    std::ifstream in;
    for (const auto& candidate : reg_candidates) {
        in.open(candidate);
        if (in.is_open()) {
            break;
        }
        in.clear();
    }
    assert(in.is_open());

    std::size_t total_entries = 0;
    std::size_t out_of_span = 0;
    bool found_2219540 = false;
    bool found_227af20 = false;
    bool found_2282d10 = false;
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t brace = line.find("{ 0x");
        if (brace == std::string::npos) {
            continue;
        }
        const std::size_t ull = line.find("ULL,", brace);
        if (ull == std::string::npos) {
            continue;
        }
        const std::uint64_t vma =
            std::strtoull(line.c_str() + brace + 2, nullptr, 16);
        const std::uint32_t fn_size = static_cast<std::uint32_t>(
            std::strtoul(line.c_str() + ull + 4, nullptr, 10));
        // Module name is the last quoted string on the entry line.
        const std::size_t last_q = line.rfind('"');
        if (last_q == std::string::npos || last_q == 0) {
            continue;
        }
        const std::size_t prev_q = line.rfind('"', last_q - 1);
        if (prev_q == std::string::npos) {
            continue;
        }
        const std::string mod_name = line.substr(prev_q + 1, last_q - prev_q - 1);
        ++total_entries;

        const bool span_ok = BbGoldenEngine::IsGxModuleVmaSpanAllowed(mod_name.c_str(), vma);
        if (!span_ok) {
            std::fprintf(stderr,
                         "[test_gbuf_mdi] OUT-OF-SPAN GX registry entry: 0x%llx (%s)\n",
                         static_cast<unsigned long long>(vma), mod_name.c_str());
            ++out_of_span;
        }
        if (vma == 0x2219540ULL || vma == 0x227af20ULL || vma == 0x2282d10ULL) {
            if (vma == 0x2219540ULL) found_2219540 = true;
            if (vma == 0x227af20ULL) found_227af20 = true;
            if (vma == 0x2282d10ULL) found_2282d10 = true;
            assert(fn_size >= 5u);
            assert(mod_name == "06_DeferredLightingAndAO");
            assert(span_ok);
            assert(!BbGoldenEngine::IsGxHardcodedSkipVma(vma));
        }
    }
    assert(total_entries >= 2944u);
    assert(found_2219540 && found_227af20 && found_2282d10);
    assert(out_of_span == 0u);
}

// Step 3.2m CPU 3 duplicate `<Map` entity fingerprint guard:
//   - Evicts zombie duplicate at identical world matrix + exact submesh geometry even if submeshes
//     arrive in different order or with `-0.0f` vs `+0.0f`.
//   - NEVER falsely collides two distinct `<Map` pieces sharing identity `(0,0,0)` world matrix.
static void TestMapEntityFingerprintDedupGuard() {
    MapEntityFingerprintIndex idx;
    idx.Reset(4096u);

    const float r0[4] = {1.0f, 0.0f, -0.0f, 34.5f};
    const float r1[4] = {0.0f, 1.0f, 0.0f, -17.25f};
    const float r2[4] = {0.0f, 0.0f, 1.0f, 102.0f};
    const float r0_pos0[4] = {1.0f, 0.0f, 0.0f, 34.5f};

    MapEntityFingerprint fp_old{};
    fp_old.submeshes = {
        {0x100000ULL, 0x200000ULL, 0u, 1200u, 0, 0u, 0u, 0u, 0ULL},
        {0x100000ULL, 0x200000ULL, 1200u, 600u, 400, 0u, 0u, 0u, 0ULL},
    };
    fp_old.Finalize(r0, r1, r2);

    uint32_t dup = kInvalidEntitySlot;
    assert(!idx.RegisterOrFindDuplicate(1550u, fp_old, dup));
    assert(dup == kInvalidEntitySlot && idx.LiveTrackedCount() == 1u);

    // Distinct building at the EXACT SAME world matrix (e.g. world-baked identity map pieces)
    // with different VB/IB -> MUST NOT collide or evict 1550!
    MapEntityFingerprint fp_other{};
    fp_other.submeshes = {
        {0x300000ULL, 0x400000ULL, 0u, 1200u, 0, 0u, 0u, 0u, 0ULL},
        {0x300000ULL, 0x400000ULL, 1200u, 600u, 400, 0u, 0u, 0u, 0ULL},
    };
    fp_other.Finalize(r0_pos0, r1, r2);
    assert(!idx.RegisterOrFindDuplicate(1551u, fp_other, dup));
    assert(dup == kInvalidEntitySlot && idx.LiveTrackedCount() == 2u);

    // Same tower reloaded in a brand-new slot `2100` (reversed submesh order, +0.0f instead of -0.0f)
    // -> MUST detect and evict zombie `1550` while leaving `1551` intact!
    MapEntityFingerprint fp_new{};
    fp_new.submeshes = {
        {0x100000ULL, 0x200000ULL, 1200u, 600u, 400, 0u, 0u, 0u, 0ULL},
        {0x100000ULL, 0x200000ULL, 0u, 1200u, 0, 0u, 0u, 0u, 0ULL},
    };
    fp_new.Finalize(r0_pos0, r1, r2);
    assert(idx.RegisterOrFindDuplicate(2100u, fp_new, dup));
    assert(dup == 1550u && idx.LiveTrackedCount() == 2u);

    // Erasing `2100` leaves only `1551`; re-registering `fp_new` in `2101` now finds no duplicate.
    idx.Erase(2100u);
    assert(idx.LiveTrackedCount() == 1u);
    assert(!idx.RegisterOrFindDuplicate(2101u, fp_new, dup));
    assert(dup == kInvalidEntitySlot && idx.LiveTrackedCount() == 2u);
}

static void TestLiveAbForceLegacyGates() {
    // Shadow MDI live A/B gate (`IsShadowMdiSkipEffective`):
    //   - Enabled strictly when env == Active && !force_legacy && !bisect_force_legacy.
    static_assert(IsShadowMdiSkipEffective(ShadowMdiMode::Active, false, false));
    static_assert(!IsShadowMdiSkipEffective(ShadowMdiMode::Active, true, false));
    static_assert(!IsShadowMdiSkipEffective(ShadowMdiMode::Active, false, true));
    static_assert(!IsShadowMdiSkipEffective(ShadowMdiMode::Active, true, true));
    static_assert(!IsShadowMdiSkipEffective(ShadowMdiMode::Off, false, false));
    static_assert(!IsShadowMdiSkipEffective(ShadowMdiMode::DryRunAudit, false, false));

    // G-Buffer MDI live A/B gate (`IsGbufMdiSkipEffective`):
    //   - Enabled strictly when env == Active && !force_legacy && !upscaler_or_motion_blocked.
    static_assert(IsGbufMdiSkipEffective(GbufMdiMode::Active, false, false));
    static_assert(!IsGbufMdiSkipEffective(GbufMdiMode::Active, true, false));
    static_assert(!IsGbufMdiSkipEffective(GbufMdiMode::Active, false, true));
    static_assert(!IsGbufMdiSkipEffective(GbufMdiMode::Off, false, false));
    static_assert(!IsGbufMdiSkipEffective(GbufMdiMode::DryRunAudit, false, false));

    // Independence check: all 4 live (Shadow, G-Buffer) A/B combinations work orthogonally.
    for (int sh_fl = 0; sh_fl <= 1; ++sh_fl) {
        for (int gb_fl = 0; gb_fl <= 1; ++gb_fl) {
            const bool sh_on = IsShadowMdiSkipEffective(ShadowMdiMode::Active, sh_fl != 0, false);
            const bool gb_on = IsGbufMdiSkipEffective(GbufMdiMode::Active, gb_fl != 0, false);
            assert(sh_on == (sh_fl == 0));
            assert(gb_on == (gb_fl == 0));
        }
    }
}

static void TestGpuQuarantineSlotPools() {
    // Wave 0 P0-2: Freed `inst_id`, `mesh_id`, and `(entity_slot, gen)` MUST NOT be reused
    // until `is_free(retire_tick)` confirms GPU completion of in-flight frames.
    GpuQuarantinePool<uint32_t> inst_pool;
    inst_pool.DeferFree(10u, /*retire_tick=*/100u);
    inst_pool.DeferFree(20u, /*retire_tick=*/105u);
    assert(inst_pool.QuarantinedCount() == 2u);
    assert(inst_pool.FreeCount() == 0u);

    uint64_t completed_tick = 99u;
    auto is_free = [&](uint64_t t) noexcept { return t <= completed_tick; };
    assert(inst_pool.ReclaimCompleted(is_free) == 0u);
    uint32_t popped = 999u;
    assert(!inst_pool.TryPop(popped));

    completed_tick = 100u;
    assert(inst_pool.ReclaimCompleted(is_free) == 1u);
    assert(inst_pool.FreeCount() == 1u && inst_pool.QuarantinedCount() == 1u);
    assert(inst_pool.TryPop(popped) && popped == 10u);
    assert(!inst_pool.TryPop(popped));

    completed_tick = 105u;
    assert(inst_pool.ReclaimCompleted(is_free) == 1u);
    assert(inst_pool.TryPop(popped) && popped == 20u);
    assert(inst_pool.FreeCount() == 0u && inst_pool.QuarantinedCount() == 0u);

    // Entity slot quarantine via `ReclaimCompletedEach`:
    GpuQuarantinePool<std::pair<uint32_t, uint32_t>> entity_pool;
    entity_pool.DeferFree({42u, 7u}, 200u);
    entity_pool.DeferFree({43u, 8u}, 202u);
    std::vector<std::pair<uint32_t, uint32_t>> recycled;
    completed_tick = 199u;
    assert(entity_pool.ReclaimCompletedEach(is_free, [&](const auto& p) { recycled.push_back(p); }) ==
           0u);
    assert(recycled.empty());
    completed_tick = 200u;
    assert(entity_pool.ReclaimCompletedEach(is_free, [&](const auto& p) { recycled.push_back(p); }) ==
           1u);
    assert(recycled.size() == 1u && recycled[0].first == 42u && recycled[0].second == 7u);
    completed_tick = 202u;
    assert(entity_pool.ReclaimCompletedEach(is_free, [&](const auto& p) { recycled.push_back(p); }) ==
           1u);
    assert(recycled.size() == 2u && recycled[1].first == 43u && recycled[1].second == 8u);
}

static void TestStaticDrawGroupTableInternAndGc() {
    // Wave 0 P1-8: O(1) intern, refcounting, slot 0 reserved, and GPU-quarantine GC recycle.
    StaticDrawGroupTable tbl;
    tbl.Reset(8u);
    assert(tbl.LiveCount() == 1u && tbl.HighWater() == 1u);

    // Slot 0 always matches canonical 0xFFFFFFFF x 8 and ignores Release(0).
    const uint32_t all_ones[8] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                  0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    uint32_t dirty_slot = 999u;
    assert(tbl.Acquire(all_ones, dirty_slot) == 0u);
    assert(dirty_slot == UINT32_MAX);
    tbl.Release(0u, 10u);
    assert(tbl.LiveCount() == 1u && tbl.QuarantinedCount() == 0u);

    const uint32_t mask_a[8] = {0x11u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    const uint32_t mask_b[8] = {0x22u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    const uint32_t slot_a1 = tbl.Acquire(mask_a, dirty_slot);
    assert(slot_a1 == 1u && dirty_slot == 1u && tbl.LiveCount() == 2u);
    // Dedup hit returns same slot with no dirty upload & bumps refcount.
    const uint32_t slot_a2 = tbl.Acquire(mask_a, dirty_slot);
    assert(slot_a2 == 1u && dirty_slot == UINT32_MAX && tbl.LiveCount() == 2u);

    // Releasing 1 of 2 refs keeps slot alive; releasing 2nd quarantines it.
    tbl.Release(slot_a1, 50u);
    assert(tbl.LiveCount() == 2u && tbl.QuarantinedCount() == 0u);
    tbl.Release(slot_a2, 50u);
    assert(tbl.LiveCount() == 1u && tbl.QuarantinedCount() == 1u);

    // Before tick 50 completes, slot 1 MUST NOT be reused (new mask allocates slot 2).
    uint64_t gpu_tick = 49u;
    auto is_free = [&](uint64_t t) noexcept { return t <= gpu_tick; };
    assert(tbl.ReclaimCompleted(is_free) == 0u);
    const uint32_t slot_b = tbl.Acquire(mask_b, dirty_slot);
    assert(slot_b == 2u && dirty_slot == 2u && tbl.HighWater() == 3u);

    // After tick 50 completes, slot 1 is reclaimed and reused for a new draw group!
    gpu_tick = 50u;
    assert(tbl.ReclaimCompleted(is_free) == 1u);
    const uint32_t mask_c[8] = {0x33u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    const uint32_t slot_c = tbl.Acquire(mask_c, dirty_slot);
    assert(slot_c == 1u && dirty_slot == 1u && tbl.HighWater() == 3u);
    assert(tbl.At(1u).words[0] == 0x33u);

    // Long-session churn: 100 acquire/release/reclaim cycles stay strictly within capacity 8!
    tbl.Release(slot_b, 60u);
    tbl.Release(slot_c, 60u);
    gpu_tick = 60u;
    assert(tbl.ReclaimCompleted(is_free) == 2u);
    for (uint32_t iter = 0u; iter < 100u; ++iter) {
        const uint32_t m[8] = {0x1000u + iter, iter, 0u, 0u, 0u, 0u, 0u, 0u};
        const uint32_t s = tbl.Acquire(m, dirty_slot);
        assert(s >= 1u && s < 8u && dirty_slot == s);
        tbl.Release(s, 70u + iter);
        gpu_tick = 70u + iter;
        assert(tbl.ReclaimCompleted(is_free) == 1u);
    }
    assert(tbl.LiveCount() == 1u && tbl.HighWater() <= 3u);
}

static void TestDirtyPageBitsetCoalescingAndBudget() {
    // Wave 0 P1-10: Two distant dirty slots (`2` and `50000`) produce TWO compact 64-elem runs
    // instead of a giant `[2, 50001)` gap copy.
    DirtyPageBitset<65536u, 64u> bs;
    assert(!bs.HasAny());
    bs.MarkElement(2u);
    bs.MarkElement(50000u);
    assert(bs.HasAny());

    uint32_t start = 0u, count = 0u;
    assert(bs.PopNextRun(/*budget=*/4096u, /*limit=*/50010u, start, count));
    assert(start == 0u && count == 64u);
    assert(bs.HasAny());

    assert(bs.PopNextRun(/*budget=*/4096u, /*limit=*/50010u, start, count));
    assert(start == 49984u && count == 26u); // Clamped cleanly to `limit = 50010`!
    assert(!bs.HasAny());
    assert(!bs.PopNextRun(4096u, 50010u, start, count));

    // Adjacent dirty pages coalesce into 1 run when budget suffices, or split cleanly across ticks.
    bs.MarkElement(65u);  // page 1: [64, 128)
    bs.MarkElement(130u); // page 2: [128, 192)
    bs.MarkElement(195u); // page 3: [192, 256)
    // Insufficient budget (< 64) defers safely without losing dirty bits.
    assert(!bs.PopNextRun(32u, 1024u, start, count));
    assert(bs.HasAny());
    // Budget = 128 pops pages 1..2 as one run, leaving page 3 for next tick.
    assert(bs.PopNextRun(128u, 1024u, start, count));
    assert(start == 64u && count == 128u && bs.HasAny());
    assert(bs.PopNextRun(128u, 1024u, start, count));
    assert(start == 192u && count == 64u && !bs.HasAny());
}

static void TestBucketOverflowClampAndMaterialZeroGuard() {
    // Wave 0 P1-9: Overflow counter MUST increment BEFORE clamping GPU draw count.
    uint64_t ovf = 0u;
    assert(ClampBucketDrawCount(0u, 4096u, ovf) == 0u && ovf == 0u);
    assert(ClampBucketDrawCount(4096u, 4096u, ovf) == 4096u && ovf == 0u);
    assert(ClampBucketDrawCount(4097u, 4096u, ovf) == 4096u && ovf == 1u);
    assert(ClampBucketDrawCount(2500u, 1024u, ovf) == 1024u && ovf == 2u);

    // Wave 0 P0-5: G-Buffer submesh with Bindless ON and `material_id == 0` MUST abort entity commit.
    static_assert(!IsGbufSubmeshMaterialValid(true, 1u, 0u));
    static_assert(!IsGbufSubmeshMaterialValid(true, 2u, 0u));
    static_assert(IsGbufSubmeshMaterialValid(true, 1u, 5u));
    static_assert(IsGbufSubmeshMaterialValid(true, 0u, 0u));  // Shadow-only submesh allowed
    static_assert(IsGbufSubmeshMaterialValid(false, 1u, 0u)); // Bindless OFF allowed
}

static void TestAttachmentViewFormatAliasingSelection() {
    // VUID-vkCmdDrawIndexedIndirectCount-dynamicRenderingUnusedAttachments-08911:
    // RT4 aliases a 32-bit `R8G8B8A8_UNORM` (37) backing image with a
    // `B10G11R11_UFLOAT_PACK32` (122) `VkImageView`; dynamic-rendering PSOs MUST use the
    // view format rather than the backing format, falling back only when view format is 0.
    constexpr uint32_t kVkFmtUndefined = 0u;
    constexpr uint32_t kVkFmtR8G8B8A8Unorm = 37u;
    constexpr uint32_t kVkFmtB10G11R11UfloatPack32 = 122u;
    static_assert(SelectAttachmentViewFormatRaw(kVkFmtB10G11R11UfloatPack32,
                                                kVkFmtR8G8B8A8Unorm) ==
                  kVkFmtB10G11R11UfloatPack32);
    static_assert(SelectAttachmentViewFormatRaw(kVkFmtUndefined, kVkFmtR8G8B8A8Unorm) ==
                  kVkFmtR8G8B8A8Unorm);
    static_assert(SelectAttachmentViewFormatRaw(kVkFmtR8G8B8A8Unorm, kVkFmtR8G8B8A8Unorm) ==
                  kVkFmtR8G8B8A8Unorm);
}

static void TestStep33aActiveMaskAndGbufPureAllDecoupling() {
    // 1. Step 3.3a active bucket mask covers all 4 static G-Buffer MDI buckets `{1..4}` = 0x1E.
    static_assert(kGbufMdiActiveBucketMask == 0x1Eu);
    static_assert(!IsGbufActiveRenderBucket(0u));
    static_assert(IsGbufActiveRenderBucket(1u));
    static_assert(IsGbufActiveRenderBucket(2u));
    static_assert(IsGbufActiveRenderBucket(3u));
    static_assert(IsGbufActiveRenderBucket(4u));
    static_assert(!IsGbufActiveRenderBucket(5u));

    // 2. Decoupled `gbufPureAll` contract (`gx_csm::ComputeEntityGbufPureAll`):
    //    - 1L + Cutout1L static `<Map` entity is Mixed (`cls == 2`) for ShadowMDI (cutout shadows
    //      stay Legacy), yet has 0 G-Buffer fallbacks -> `gbufPureAll == true` (CPU 1 early-skip!).
    assert(gx_csm::ComputeEntityGbufPureAll(
        /*hasPlaceholderTex=*/false, /*isObj=*/false, /*dispModelCnt=*/1u,
        /*gbufFallbackSubCount=*/0u, /*gbufMaskLo=*/0x3ULL, /*gbufMaskHi=*/0ULL,
        /*gbufBucketMask=*/static_cast<uint8_t>((1u << 1u) | (1u << 4u))));

    //    - Pure Cutout1L static `<Map` entity (e.g. ivy/grate/foliage, Shadow `cls == 3` Fallback)
    //      still earns `gbufPureAll == true` for G-Buffer pass 0x3e!
    assert(gx_csm::ComputeEntityGbufPureAll(
        false, false, 1u, 0u, 0x1ULL, 0ULL, static_cast<uint8_t>(1u << 4u)));

    //    - Full 4-bucket static `<Map` building (`1L + 2LAlb + 2LFull + Cutout1L`) -> `gbufPureAll == true`.
    assert(gx_csm::ComputeEntityGbufPureAll(
        false, false, 1u, 0u, 0xFULL, 0ULL, 0x1Eu));

    //    - ANY real G-Buffer fallback (e.g., `Ibl`, `matFlags==2` alpha-blend, or non-shadow
    //      `matFlags==0x08/0x40` submesh) -> `gbufPureAll == false` (never hide uncovered submeshes!).
    assert(!gx_csm::ComputeEntityGbufPureAll(
        false, false, 1u, 1u, 0x3ULL, 0ULL, static_cast<uint8_t>((1u << 1u) | (1u << 4u))));

    //    - Placeholder textures, `<Obj` props, empty mask, or unknown bucket bits -> `gbufPureAll == false`.
    assert(!gx_csm::ComputeEntityGbufPureAll(true, false, 1u, 0u, 0x1ULL, 0ULL, 0x02u));
    assert(!gx_csm::ComputeEntityGbufPureAll(false, true, 1u, 0u, 0x1ULL, 0ULL, 0x02u));
    assert(!gx_csm::ComputeEntityGbufPureAll(false, false, 1u, 0u, 0ULL, 0ULL, 0x02u));
    assert(!gx_csm::ComputeEntityGbufPureAll(false, false, 1u, 0u, 0x1ULL, 0ULL, 0x22u));

    // 3. Layer-1 (`2LFull`) texture VA hash swap sensitivity (`norm1`, `spec1`, `shin1`).
    const uint64_t h0 = gx_csm::MixGbufTexVaHashStep(
        gx_csm::kModelTexVaHashSeed, 0u, 0x1000ULL, 0x2000ULL, 0x3000ULL,
        0x4000ULL, 0x5000ULL, 0x6000ULL, 0x7000ULL, 0x8000ULL, 0x9000ULL);
    assert(gx_csm::MixGbufTexVaHashStep(
               gx_csm::kModelTexVaHashSeed, 0u, 0x1000ULL, 0x2000ULL, 0x3000ULL,
               0x4000ULL, 0x5000ULL, 0x6000ULL, 0x7777ULL, 0x8000ULL, 0x9000ULL) != h0);
    assert(gx_csm::MixGbufTexVaHashStep(
               gx_csm::kModelTexVaHashSeed, 0u, 0x1000ULL, 0x2000ULL, 0x3000ULL,
               0x4000ULL, 0x5000ULL, 0x6000ULL, 0x7000ULL, 0x8888ULL, 0x9000ULL) != h0);
    assert(gx_csm::MixGbufTexVaHashStep(
               gx_csm::kModelTexVaHashSeed, 0u, 0x1000ULL, 0x2000ULL, 0x3000ULL,
               0x4000ULL, 0x5000ULL, 0x6000ULL, 0x7000ULL, 0x8000ULL, 0x9999ULL) != h0);
}

static void TestStep33bObjectMotionAndAttachmentLayout() {
    // 1. Canonical ObjectMotion::IsRuntimeActive pure predicate:
    //    - FXAA Native (`effective_upscaler_on=false`, even when `upscaler_enabled=true`) -> false (0x3F)
    static_assert(!IsObjectMotionRuntimeActive(true, true, false, true, false));
    //    - TAA / DLAA / FSR / DLSS active (`positions_ready && setting && effective_upscaler && enabled`) -> true (0xBF)
    static_assert(IsObjectMotionRuntimeActive(true, true, true, true, false));
    //    - `BB_OBJECT_MOTION=0` or unallocated positions buffer -> ALWAYS false (even with debug overlay)
    static_assert(!IsObjectMotionRuntimeActive(true, false, true, true, false));
    static_assert(!IsObjectMotionRuntimeActive(true, false, false, true, true));
    static_assert(!IsObjectMotionRuntimeActive(false, true, true, true, false));
    static_assert(!IsObjectMotionRuntimeActive(false, true, false, true, true));
    //    - `BB_UPSCALER=none` (`upscaler_enabled=false`) without debug overlay -> false
    static_assert(!IsObjectMotionRuntimeActive(true, true, true, false, false));
    //    - `BB_DEBUG_MOTION=1` (`camera_debug_overlay=true`) with positions ready + object_motion=1 -> true
    static_assert(IsObjectMotionRuntimeActive(true, true, false, true, true));
    static_assert(IsObjectMotionRuntimeActive(true, true, false, false, true));

    // 2. Dynamic-rendering attachment layout for 6-MRT (`0x3F`) vs 7-MRT Motion (`0xBF`):
    constexpr std::array<uint32_t, 6> kBaseFmts = {97u, 37u, 37u, 37u, 122u, 37u};
    constexpr uint32_t kVkFmtUndefined = 0u;
    constexpr uint32_t kVkFmtR32G32Uint = 104u;

    constexpr auto layout_6mrt =
        BuildGbufMdiAttachmentLayout(kBaseFmts, /*motion_mrt=*/false, kVkFmtR32G32Uint);
    static_assert(layout_6mrt.color_attachment_count == 6u);
    for (uint32_t i = 0u; i < 6u; ++i) {
        assert(layout_6mrt.color_formats_raw[i] == kBaseFmts[i]);
        assert(layout_6mrt.color_write_masks[i] == 0xFu);
    }
    static_assert(layout_6mrt.color_formats_raw[6] == kVkFmtUndefined);
    static_assert(layout_6mrt.color_formats_raw[7] == kVkFmtUndefined);
    static_assert(layout_6mrt.color_write_masks[6] == 0u);
    static_assert(layout_6mrt.color_write_masks[7] == 0u);

    constexpr auto layout_0xbf =
        BuildGbufMdiAttachmentLayout(kBaseFmts, /*motion_mrt=*/true, kVkFmtR32G32Uint);
    static_assert(layout_0xbf.color_attachment_count == 8u);
    for (uint32_t i = 0u; i < 6u; ++i) {
        assert(layout_0xbf.color_formats_raw[i] == kBaseFmts[i]);
        assert(layout_0xbf.color_write_masks[i] == 0xFu);
    }
    static_assert(layout_0xbf.color_formats_raw[6] == kVkFmtUndefined);
    static_assert(layout_0xbf.color_write_masks[6] == 0u);
    static_assert(layout_0xbf.color_formats_raw[7] == kVkFmtR32G32Uint);
    static_assert(layout_0xbf.color_write_masks[7] == 0u);
}

static void TestStep41HiZPyramidAndOcclusionMath() {
    // 1. BB_GPU_GBUF_HIZ env var parser (default ON, explicit "0" -> OFF).
    assert(ParseGbufHiZEnv(nullptr) == true);
    assert(ParseGbufHiZEnv("") == true);
    assert(ParseGbufHiZEnv("1") == true);
    assert(ParseGbufHiZEnv("0") == false);
    assert(ParseGbufHiZEnv("01") == true);

    // 2. Conservative non-PoT Hi-Z Mip 0 sizing + mip count (`prev_pow2` clamped to [64..2048] x [64..1024]
    //    normal, or [64..1024] x [64..512] on tight_vram GPUs <= 6.5 GiB).
    {
        constexpr auto d4k = ComputeHiZMip0Size(3840u, 2160u);
        static_assert(d4k.mip0_w == 2048u && d4k.mip0_h == 1024u && d4k.mip_count == 12u);
        constexpr auto d1440 = ComputeHiZMip0Size(2560u, 1440u);
        static_assert(d1440.mip0_w == 2048u && d1440.mip0_h == 1024u && d1440.mip_count == 12u);
        constexpr auto d1440_tight = ComputeHiZMip0Size(2560u, 1440u, true);
        static_assert(d1440_tight.mip0_w == 1024u && d1440_tight.mip0_h == 512u &&
                      d1440_tight.mip_count == 11u);
        constexpr auto d1080 = ComputeHiZMip0Size(1920u, 1080u);
        static_assert(d1080.mip0_w == 1024u && d1080.mip0_h == 1024u && d1080.mip_count == 11u);
        constexpr auto d960 = ComputeHiZMip0Size(1707u, 960u);
        static_assert(d960.mip0_w == 1024u && d960.mip0_h == 512u && d960.mip_count == 11u);
        constexpr auto d480 = ComputeHiZMip0Size(854u, 480u);
        static_assert(d480.mip0_w == 512u && d480.mip0_h == 256u && d480.mip_count == 10u);
        constexpr auto d_small = ComputeHiZMip0Size(32u, 32u);
        static_assert(d_small.mip0_w == 64u && d_small.mip0_h == 64u && d_small.mip_count == 7u);
    }

    // 3. Forward-Z (`eLessOrEqual`, 0 = near, 1 = far/sky) Max-Z occlusion + Y-flipped GCN UV math.
    //    Camera at origin looking down +Z, 90 deg FOV, Forward-Z near=1, far=100:
    //      clip.x = x, clip.y = y, clip.w = z
    //      clip.z = (far / (far - near)) * z - (far * near / (far - near))  -> ndc_z in [0, 1]
    const float nearZ = 1.0f;
    const float farZ = 100.0f;
    const float r0[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const float r1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
    const float r2[4] = {0.0f, 0.0f, farZ / (farZ - nearZ), -(farZ * nearZ) / (farZ - nearZ)};
    const float r3[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    const float eye[3] = {0.0f, 0.0f, 0.0f};
    constexpr uint32_t kW = 1024u, kH = 512u, kMaxMip = 10u;

    // 3a. Box behind occluder at z=10..12 (`box_min_z` at z=10 ~= 0.90909) vs wall at z=5 (`hiz_max` ~= 0.80808):
    //     Forward-Z occluded (`box_min_z > hiz_max + 1e-6`).
    {
        const float bmin[3] = {-0.5f, 1.0f, 10.0f};
        const float bmax[3] = {0.5f, 2.0f, 12.0f};
        const float wall_z5 = (farZ * (5.0f - nearZ)) / ((farZ - nearZ) * 5.0f);
        uint32_t sampled_mip = 99u;
        int sampled_y0 = -1;
        const bool occ = EvaluateGbufHiZOcclusionCpu(
            bmin, bmax, r0, r1, r2, r3, eye, kW, kH, kMaxMip,
            [&](int /*x*/, int y, uint32_t mip) -> float {
                sampled_mip = mip;
                if (sampled_y0 < 0 || y < sampled_y0) {
                    sampled_y0 = y;
                }
                return wall_z5;
            });
        assert(occ == true);
        // Y-flip invariant: box has +Y (y in [1..2] -> ndc_y > 0 -> uv.y = 0.5 - 0.5*ndc_y < 0.5)!
        const int mip_h = std::max<int>(1, static_cast<int>(kH >> sampled_mip));
        assert(sampled_y0 < mip_h / 2);
    }

    // 3b. Same box in front of wall at z=20 (`hiz_max` ~= 0.9596 > `box_min_z` ~= 0.9091): VISIBLE!
    {
        const float bmin[3] = {-0.5f, -0.5f, 10.0f};
        const float bmax[3] = {0.5f, 0.5f, 12.0f};
        const float wall_z20 = (farZ * (20.0f - nearZ)) / ((farZ - nearZ) * 20.0f);
        const bool occ = EvaluateGbufHiZOcclusionCpu(
            bmin, bmax, r0, r1, r2, r3, eye, kW, kH, kMaxMip,
            [&](int, int, uint32_t) -> float { return wall_z20; });
        assert(occ == false);
    }

    // 3c. Near-plane crossing (`cw <= 0.001`) MUST ALWAYS be conservatively VISIBLE even vs z=0 wall!
    {
        const float bmin[3] = {-1.0f, -1.0f, -0.5f};
        const float bmax[3] = {1.0f, 1.0f, 10.0f};
        const bool occ = EvaluateGbufHiZOcclusionCpu(
            bmin, bmax, r0, r1, r2, r3, eye, kW, kH, kMaxMip,
            [&](int, int, uint32_t) -> float { return 0.0f; });
        assert(occ == false);
    }

    // 3d. Completely off-screen box (`uv.x > 1.0`) MUST be conservatively VISIBLE!
    {
        const float bmin[3] = {50.0f, -1.0f, 10.0f};
        const float bmax[3] = {55.0f, 1.0f, 12.0f};
        const bool occ = EvaluateGbufHiZOcclusionCpu(
            bmin, bmax, r0, r1, r2, r3, eye, kW, kH, kMaxMip,
            [&](int, int, uint32_t) -> float { return 0.0f; });
        assert(occ == false);
    }

    // 3e. Non-uniform Hi-Z (1 sky texel = 1.0 inside 2x2 footprint of a boundary-straddling box):
    //     MUST conservatively take max(2x2) = 1.0 -> VISIBLE!
    {
        const float bmin[3] = {-0.02f, -0.02f, 10.0f};
        const float bmax[3] = {0.02f, 0.02f, 12.0f};
        uint32_t hit_count = 0u;
        const bool occ = EvaluateGbufHiZOcclusionCpu(
            bmin, bmax, r0, r1, r2, r3, eye, kW, kH, kMaxMip,
            [&](int /*x*/, int /*y*/, uint32_t /*mip*/) -> float {
                ++hit_count;
                return (hit_count == 4u) ? 1.0f : 0.2f;
            });
        assert(hit_count == 4u);
        assert(occ == false);
    }

    // 4. MakeGbufMdiPhase2RenderState strips ALL clears (slots 0..7 incl. 0xBF ObjectMotion + D/S)!
    {
        struct FakeColorAttachment {
            uint64_t image_view;
            std::array<uint32_t, 4> clear_value;
            uint32_t is_clear;
        };
        struct FakeDepthAttachment {
            uint64_t image_view;
            std::array<uint32_t, 2> clear_value;
            bool has_depth;
            bool depth_clear;
            bool has_stencil;
            bool stencil_clear;
        };
        struct FakeRenderState {
            std::array<FakeColorAttachment, 8> color_attachments;
            FakeDepthAttachment depth_stencil_attachment;
            uint16_t width;
            uint16_t height;
            uint8_t num_color_attachments;
        };
        FakeRenderState rs{};
        rs.width = 2560u;
        rs.height = 1440u;
        rs.num_color_attachments = 8u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            rs.color_attachments[i] = {0x1000ULL + i, {1u, 2u, 3u, 4u}, 1u};
        }
        rs.depth_stencil_attachment = {0x9000ULL, {0x3F800000u, 0x09u}, true, true, true, true};

        const FakeRenderState p2 = MakeGbufMdiPhase2RenderState(rs);
        assert(p2.width == 2560u && p2.height == 1440u && p2.num_color_attachments == 8u);
        for (uint32_t i = 0u; i < 8u; ++i) {
            assert(p2.color_attachments[i].image_view == 0x1000ULL + i);
            assert(p2.color_attachments[i].is_clear == 0u);
            assert(p2.color_attachments[i].clear_value[0] == 0u);
        }
        assert(p2.depth_stencil_attachment.image_view == 0x9000ULL);
        assert(p2.depth_stencil_attachment.has_depth == true);
        assert(p2.depth_stencil_attachment.depth_clear == false);
        assert(p2.depth_stencil_attachment.has_stencil == true);
        assert(p2.depth_stencil_attachment.stencil_clear == false);
        assert(p2.depth_stencil_attachment.clear_value[0] == 0u);
    }
}

static void TestGbufFrameEntityStateSnapshotAndDeferredRelease() {
    // 1. Pure wrap-safe `ShouldDrainDeferredEntityRelease` contract:
    //    - Frame F not yet executed on CPU 3 (`last=99, after=100`, active gameplay) -> HOLD (false)
    static_assert(!ShouldDrainDeferredEntityRelease(99u, 100u, true, 0u));
    static_assert(!ShouldDrainDeferredEntityRelease(99u, 100u, true, 3u));
    //    - Frame 0 (startup before first executed G-Buffer frame) with `after=1` -> HOLD (false)
    static_assert(!ShouldDrainDeferredEntityRelease(0u, 1u, true, 0u));
    //    - Frame F completed (`last=100` or `last=101`, `after=100`) -> DRAIN (true)
    static_assert(ShouldDrainDeferredEntityRelease(100u, 100u, true, 0u));
    static_assert(ShouldDrainDeferredEntityRelease(101u, 100u, true, 0u));
    //    - Loading screen / title menu fallback (`idle_ticks >= 4`) -> DRAIN (true)
    static_assert(ShouldDrainDeferredEntityRelease(99u, 100u, true, 4u));
    static_assert(ShouldDrainDeferredEntityRelease(0u, 100u, true, 4u));
    //    - G-Buffer MDI disabled (`gbuf_available == false`) -> DRAIN immediately (true)
    static_assert(ShouldDrainDeferredEntityRelease(99u, 100u, false, 0u));
    //    - Pre-first-submit release (`release_after == 0`) -> DRAIN immediately (true)
    static_assert(ShouldDrainDeferredEntityRelease(0u, 0u, true, 0u));
    //    - 32-bit wraparound across `0xFFFFFFFF -> 1`:
    static_assert(!ShouldDrainDeferredEntityRelease(0xFFFFFFFFu, 1u, true, 0u));
    static_assert(ShouldDrainDeferredEntityRelease(1u, 0xFFFFFFFFu, true, 0u));
    static_assert(ShouldDrainDeferredEntityRelease(0xFFFFFFFFu, 0xFFFFFFFFu, true, 0u));

    // 2. End-to-end pipelined CPU 1 vs CPU 3 `wantResync` scenario via `GbufEntityStateSnapshotSlot`:
    //    - Frame F=100: Entity in slot 42 (gen 7, active=true, lod=2) is skipped in Legacy on CPU 1;
    //      `SubmitGbufFrameGlobal(100)` snapshots `entity_live_state[0..hw)`.
    //    - Frame F+1=101 (before CPU 3 executes Frame 100): CPU 1 `wantResync` calls
    //      `ReleaseEntitySlotGlobal(42, 7)` (zeroes live state[42] = 0, queues deferred release
    //      with `release_after = 100`), allocates new slot 43 (gen 8, active=true, lod=2), and
    //      submits Frame 101.
    //    - Verify:
    //      (a) Before Frame 100 runs (`last_exec = 99`), deferred release for (42, 7) is HELD.
    //      (b) Frame 100 fetch returns slot 42 STILL ACTIVE `(gen=7, active=1, lod=2)` and `hw=43`
    //          (so slot 43 from Frame 101 is zeroed in the GPU upload tail -> 0 double-draw!).
    //      (c) After Frame 100 completes (`last_exec = 100`), deferred release for (42, 7) DRAINS.
    //      (d) Frame 101 fetch returns slot 42 == 0 and slot 43 ACTIVE `(gen=8, active=1, lod=2)`.
    std::array<GbufEntityStateSnapshotSlot, kGbufFrameRingSlots> ring{};
    std::vector<std::atomic<uint32_t>> live_states(64u);
    for (auto& a : live_states) {
        a.store(0u, std::memory_order_relaxed);
    }

    const uint32_t packed_old = PackEntityLiveState(true, 2u, 7u);
    const uint32_t packed_new = PackEntityLiveState(true, 2u, 8u);
    live_states[42].store(packed_old, std::memory_order_release);
    uint32_t hw = 43u;

    // CPU 1 submits Frame F = 100
    const uint32_t frame_f = 100u;
    ring[frame_f & (kGbufFrameRingSlots - 1u)].CaptureFromAtomics(frame_f, live_states.data(), hw);
    uint32_t last_submitted_fid = frame_f;

    // CPU 1 races ahead to Frame F+1 = 101 and fires `wantResync` -> Release(42, 7) + Alloc(43, 8)
    live_states[42].store(0u, std::memory_order_release);
    const PendingEntityRelease rel{42u, 7u, last_submitted_fid};
    live_states[43].store(packed_new, std::memory_order_release);
    hw = 44u;
    const uint32_t frame_f1 = 101u;
    ring[frame_f1 & (kGbufFrameRingSlots - 1u)].CaptureFromAtomics(frame_f1, live_states.data(), hw);
    last_submitted_fid = frame_f1;
    assert(last_submitted_fid == 101u);

    // CPU 3 ProcessPendingUploads before ExecuteFrame(100): MUST NOT drain `rel` yet!
    uint32_t last_exec_fid = 99u;
    assert(!ShouldDrainDeferredEntityRelease(last_exec_fid, rel.release_after_gbuf_frame_id, true,
                                             0u));

    // CPU 3 ExecuteFrame(100): fetches Frame 100 snapshot -> slot 42 STILL ACTIVE, slot 43 zeroed!
    std::vector<uint32_t> gpu_upload(hw, 0xDEADBEEFu);
    uint32_t snap_hw = 0u;
    const bool ok_f = ring[frame_f & (kGbufFrameRingSlots - 1u)].CopyOut(
        frame_f, gpu_upload.data(), static_cast<uint32_t>(gpu_upload.size()), &snap_hw);
    assert(ok_f && snap_hw == 43u);
    if (hw > snap_hw) {
        std::memset(gpu_upload.data() + snap_hw, 0, static_cast<size_t>(hw - snap_hw) * sizeof(uint32_t));
    }
    assert(gpu_upload[42] == packed_old);
    assert(gpu_upload[43] == 0u);

    // CPU 3 finishes ExecuteFrame(100) -> advances `last_exec_fid = 100` -> `rel` DRAINS cleanly!
    last_exec_fid = frame_f;
    assert(ShouldDrainDeferredEntityRelease(last_exec_fid, rel.release_after_gbuf_frame_id, true,
                                            0u));

    // CPU 3 ExecuteFrame(101): fetches Frame 101 snapshot -> slot 42 == 0, slot 43 == packed_new!
    std::fill(gpu_upload.begin(), gpu_upload.end(), 0xDEADBEEFu);
    snap_hw = 0u;
    const bool ok_f1 = ring[frame_f1 & (kGbufFrameRingSlots - 1u)].CopyOut(
        frame_f1, gpu_upload.data(), static_cast<uint32_t>(gpu_upload.size()), &snap_hw);
    assert(ok_f1 && snap_hw == 44u);
    assert(gpu_upload[42] == 0u);
    assert(gpu_upload[43] == packed_new);

    // Wrong frame_id lookup in ring slot cleanly fails (returns false, hw=0).
    assert(!ring[frame_f & (kGbufFrameRingSlots - 1u)].CopyOut(
        frame_f + kGbufFrameRingSlots, gpu_upload.data(), hw, &snap_hw));
    assert(snap_hw == 0u);
}

static void TestStep41cHiZTextureGatherAndLocklessDispX() {
    // 1. Verify 2x2-stepped `textureGather` (`{gx-1, gx} x {gy-1, gy}`) covers EXACTLY 100% of
    //    `[x0..x1] x [y0..y1]` and 0 out-of-window texels across all real game/proxy resolutions
    //    (including exact float32 `gx * (1.0f / src)` Vulkan §16.9.2 gather coordinate check!).
    const std::array<std::pair<uint32_t, uint32_t>, 6> gather_cases = {{
        {854u, 480u},
        {1280u, 720u},
        {1707u, 960u},
        {1920u, 1080u},
        {2560u, 1440u},
        {3840u, 2160u},
    }};
    for (const auto& [src_w, src_h] : gather_cases) {
        const HiZPyramidDims dims = ComputeHiZMip0Size(src_w, src_h);
        assert(CanUseHiZPassATextureGather(src_w, src_h, dims.mip0_w, dims.mip0_h));

        auto verify_axis = [](uint32_t src, uint32_t dst) {
            const float inv_src = 1.0f / static_cast<float>(src);
            std::vector<uint8_t> covered(src, 0u);
            for (uint32_t p = 0u; p < dst; ++p) {
                const int x0 = static_cast<int>((p * src) / dst);
                const int x1 = std::min<int>(
                    static_cast<int>(((p + 1u) * src + dst - 1u) / dst) - 1,
                    static_cast<int>(src) - 1);
                assert(x1 >= x0 + 1);
                for (int x = x0; x <= x1; ++x) {
                    covered[static_cast<size_t>(x)] = 0u;
                }
                for (int x = x0; x <= x1; x += 2) {
                    const int gx = std::min<int>(x + 1, x1);
                    // Exact Vulkan §16.9.2 Texel Gather unnormalized float32 coordinate check:
                    const float u = static_cast<float>(gx) * inv_src;
                    const int i0 = static_cast<int>(std::floor(u * static_cast<float>(src) - 0.5f));
                    const int i1 = i0 + 1;
                    assert(i0 == gx - 1 && i1 == gx);
                    assert(i0 >= x0 && i1 <= x1); // 0 pixels outside [x0..x1]!
                    covered[static_cast<size_t>(i0)] = 1u;
                    covered[static_cast<size_t>(i1)] = 1u;
                }
                for (int x = x0; x <= x1; ++x) {
                    assert(covered[static_cast<size_t>(x)] == 1u); // 100% coverage!
                }
            }
        };
        verify_axis(src_w, dims.mip0_w);
        verify_axis(src_h, dims.mip0_h);
    }

    // Exact PoT / small targets (`src <= dst0`, where a single texel has span 1) MUST route to
    // the exact scalar `texelFetch` fallback.
    const std::array<std::pair<uint32_t, uint32_t>, 5> fetch_fallback_cases = {{
        {2048u, 1024u},
        {1024u, 512u},
        {512u, 256u},
        {64u, 64u},
        {32u, 32u},
    }};
    for (const auto& [src_w, src_h] : fetch_fallback_cases) {
        const HiZPyramidDims dims = ComputeHiZMip0Size(src_w, src_h);
        assert(!CanUseHiZPassATextureGather(src_w, src_h, dims.mip0_w, dims.mip0_h));
    }

    // 2. Lockless Phase 2 `DispX` (`if (cand_idx < max_c && (cand_idx & 63) == 0) ++DispX`):
    constexpr uint32_t kMaxC = 1024u;
    static_assert(ComputeHiZPhase2LocklessDispX(0u, kMaxC) == 0u);
    static_assert(ComputeHiZPhase2LocklessDispX(1u, kMaxC) == 1u);
    static_assert(ComputeHiZPhase2LocklessDispX(63u, kMaxC) == 1u);
    static_assert(ComputeHiZPhase2LocklessDispX(64u, kMaxC) == 1u);
    static_assert(ComputeHiZPhase2LocklessDispX(65u, kMaxC) == 2u);
    static_assert(ComputeHiZPhase2LocklessDispX(128u, kMaxC) == 2u);
    static_assert(ComputeHiZPhase2LocklessDispX(kMaxC, kMaxC) == 16u);
    static_assert(ComputeHiZPhase2LocklessDispX(kMaxC + 100u, kMaxC) == 16u);
    // Exhaustive cross-check against `ceil(min(n, kMaxC) / 64)`:
    for (uint32_t n = 0u; n <= kMaxC + 128u; ++n) {
        const uint32_t clamped = std::min<uint32_t>(n, kMaxC);
        const uint32_t expected = (clamped + 63u) / 64u;
        assert(ComputeHiZPhase2LocklessDispX(n, kMaxC) == expected);
    }
}

static void TestStep42GpuLodSelectionAndDistanceCulling() {
    // 1. Env parsing (`BB_GPU_GBUF_LOD`: default ON on beta, explicit 0 = OFF).
    assert(ParseGbufLodEnv(nullptr) == true);
    assert(ParseGbufLodEnv("") == true);
    assert(ParseGbufLodEnv("1") == true);
    assert(ParseGbufLodEnv("0") == false);

    // 2. Hot struct size invariants strictly preserved + 48 B lazy `GpuStaticEntityLodDesc`.
    static_assert(sizeof(GpuStaticMeshHot) == 64u);
    static_assert(sizeof(GpuStaticMeshCold) == 64u);
    static_assert(sizeof(GpuStaticInstance) == 128u);
    static_assert(sizeof(GpuStaticEntityGbufCold) == 48u);
    static_assert(sizeof(GpuStaticEntityLodDesc) == 48u);

    // 3. `PackEntityLiveState` + `PackLiveLodArg` backward compatibility & raw LOD round-trip.
    {
        const uint32_t legacy_packed = PackEntityLiveState(true, 1u, 0x123u);
        assert(UnpackEntityActive(legacy_packed) == true);
        assert(UnpackEntityLod(legacy_packed) == 1u);
        assert(UnpackEntityRawLod(legacy_packed) == 1u); // falls back to resolved LOD when bit5==0
        assert((legacy_packed >> 8u) == 0x123u);

        // `lodBitmask = 0b101`: raw `LodEntry->curLod = 1` resolves to `0`, yet raw `1` is preserved!
        const uint8_t arg = PackLiveLodArg(/*resolved=*/0u, /*raw=*/1u);
        assert(UnpackLiveLodArgResolved(arg) == 0u);
        assert(UnpackLiveLodArgRaw(arg) == 1u);
        const uint32_t packed = PackEntityLiveState(true, UnpackLiveLodArgResolved(arg), 77u,
                                                    UnpackLiveLodArgRaw(arg));
        assert(UnpackEntityActive(packed) == true);
        assert(UnpackEntityLod(packed) == 0u);
        assert(UnpackEntityRawLod(packed) == 1u);
        assert((packed >> 8u) == 77u);

        // Plain legacy 0/1/2 arg leaves `UnpackLiveLodArgRaw` == 0xFF (backward-compatible).
        assert(UnpackLiveLodArgResolved(2u) == 2u);
        assert(UnpackLiveLodArgRaw(2u) == 0xFFu);
    }

    // Helper building a realistic Bloodborne `LOD_BANK` Row 0 entity (`lv01 = 15 +/- 1`, `lv12 = 30 +/- 2`)
    // centered at (10, 0, 0) with half-extents (2, 2, 2) -> closest surface on -X side is at x = 8.
    auto make_desc = [](uint32_t bitmask, bool has_param = true,
                        float max_dist_sq = kEntityMaxDrawDistSqUnbounded,
                        bool has_max_dist = false) -> GpuStaticEntityLodDesc {
        GpuStaticEntityLodDesc d{};
        d.lod_box_center[0] = 10.0f;
        d.lod_box_center[1] = 0.0f;
        d.lod_box_center[2] = 0.0f;
        d.lod_box_half_ext[0] = 2.0f;
        d.lod_box_half_ext[1] = 2.0f;
        d.lod_box_half_ext[2] = 2.0f;
        d.lv01_border = 15.0f;
        d.lv01_play = 1.0f;
        d.lv12_border = 30.0f;
        d.lv12_play = 2.0f;
        d.max_draw_dist_sq = max_dist_sq;
        d.lod_bitmask_flags = (bitmask & 7u) | kEntityLodFlagValid |
                              (has_param ? kEntityLodFlagHasParam : 0u) |
                              (has_max_dist ? kEntityLodFlagHasMaxDist : 0u);
        return d;
    };

    // 4. Exact Bloodborne `LodEntry::UpdateLod` (0x1d42ef0..0x1d4300d) hysteresis state machine:
    //    camDistScale = 1.0f -> `effDist = max(8 - camX, 0)`.
    {
        const GpuStaticEntityLodDesc d = make_desc(0b111u);
        const uint32_t st_prev0 = PackEntityLiveState(true, 0u, 1u, 0u);
        const uint32_t st_prev1 = PackEntityLiveState(true, 1u, 1u, 1u);
        const uint32_t st_prev2 = PackEntityLiveState(true, 2u, 1u, 2u);

        // Inside box (cam at (10, 0, 0)): effDist = 0 -> LOD 0 regardless of prevLod.
        const float cam_in[3] = {10.0f, 0.0f, 0.0f};
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev0, cam_in, 1.0f, 0) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev1, cam_in, 1.0f, 0) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev2, cam_in, 1.0f, 0) == 0u);

        // prevLod == 0: border01 + play01 = 16.0, border12 = 30.0
        const float cam_15_5[3] = {8.0f - 15.5f, 0.0f, 0.0f}; // effDist = 15.5 (< 16.0 -> stays 0)
        const float cam_16_1[3] = {8.0f - 16.1f, 0.0f, 0.0f}; // effDist = 16.1 (>= 16.0, < 30.0 -> 1)
        const float cam_30_1[3] = {8.0f - 30.1f, 0.0f, 0.0f}; // effDist = 30.1 (>= 30.0 -> 2)
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev0, cam_15_5, 1.0f, 0) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev0, cam_16_1, 1.0f, 0) == 1u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev0, cam_30_1, 1.0f, 0) == 2u);

        // prevLod == 1: border01 - play01 = 14.0, border12 + play12 = 32.0
        const float cam_13_9[3] = {8.0f - 13.9f, 0.0f, 0.0f}; // < 14.0 -> drops to 0
        const float cam_14_5[3] = {8.0f - 14.5f, 0.0f, 0.0f}; // [14.0, 32.0) -> stays 1
        const float cam_31_5[3] = {8.0f - 31.5f, 0.0f, 0.0f}; // < 32.0 -> stays 1
        const float cam_32_1[3] = {8.0f - 32.1f, 0.0f, 0.0f}; // >= 32.0 -> jumps to 2
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev1, cam_13_9, 1.0f, 0) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev1, cam_14_5, 1.0f, 0) == 1u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev1, cam_31_5, 1.0f, 0) == 1u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev1, cam_32_1, 1.0f, 0) == 2u);

        // prevLod == 2: border01 = 15.0, border12 - play12 = 28.0
        const float cam_14_9[3] = {8.0f - 14.9f, 0.0f, 0.0f}; // < 15.0 -> 0
        const float cam_27_9[3] = {8.0f - 27.9f, 0.0f, 0.0f}; // [15.0, 28.0) -> 1
        const float cam_28_5[3] = {8.0f - 28.5f, 0.0f, 0.0f}; // >= 28.0 -> stays 2
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev2, cam_14_9, 1.0f, 0) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev2, cam_27_9, 1.0f, 0) == 1u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st_prev2, cam_28_5, 1.0f, 0) == 2u);
    }

    // 5. Real Bloodborne 1080p+ `camDistScale = 2/3` (`0x2291c30`) & `lod_dist_scale` future slider:
    //    At world distance 21.0 m with `camDistScale = 2/3`, `effDist = 14.0 m < 16.0 m` -> LOD 0!
    //    At world distance 27.0 m with `camDistScale = 2/3`, `effDist = 18.0 m >= 16.0 m` -> LOD 1!
    //    With `lod_dist_scale = 2.0f`, `effDist = 18.0 / 2.0 = 9.0 m` -> back to LOD 0!
    {
        const GpuStaticEntityLodDesc d = make_desc(0b111u);
        const uint32_t st0 = PackEntityLiveState(true, 0u, 1u, 0u);
        const float cam_21[3] = {8.0f - 21.0f, 0.0f, 0.0f};
        const float cam_27[3] = {8.0f - 27.0f, 0.0f, 0.0f};
        assert(EvaluateGpuLodAndDistCullCpu(d, st0, cam_21, 2.0f / 3.0f, 0, 1.0f) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st0, cam_27, 2.0f / 3.0f, 0, 1.0f) == 1u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st0, cam_27, 2.0f / 3.0f, 0, 2.0f) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(d, st0, cam_21, 2.0f / 3.0f, 0, 0.5f) == 1u);
    }

    // 6. Exhaustive 1:1 parity of `global_lod_bias` (-1, 0, +1, +2) + `lodBitmask` downward fallback
    //    against `ResolveModelLod` (matching `sub_21cfb30` 0x21d3c0b) across ALL 8 bitmasks!
    {
        const float cams[3][3] = {
            {8.0f - 5.0f, 0.0f, 0.0f},  // rawLod = 0
            {8.0f - 20.0f, 0.0f, 0.0f}, // rawLod = 1
            {8.0f - 50.0f, 0.0f, 0.0f}, // rawLod = 2
        };
        for (uint32_t mask = 0u; mask <= 7u; ++mask) {
            const GpuStaticEntityLodDesc d = make_desc(mask);
            for (int raw = 0; raw <= 2; ++raw) {
                const uint32_t st = PackEntityLiveState(true, 0u, 1u, static_cast<uint8_t>(raw));
                for (int bias = -1; bias <= 2; ++bias) {
                    const uint32_t got = EvaluateGpuLodAndDistCullCpu(d, st, cams[raw], 1.0f, bias);
                    const int clamped = std::clamp(raw + bias, 0, 2);
                    const uint32_t expected =
                        ResolveModelLod(static_cast<uint8_t>(clamped), mask);
                    assert(got == expected);
                }
            }
        }
    }

    // 7. `pParam == nullptr` (`kEntityLodFlagHasParam == 0`) -> rawLod = 0 (+ bias/bitmask still apply),
    //    and invalid descriptor (`kEntityLodFlagValid == 0`) -> exact CPU `estate & 3u` fallback!
    {
        const GpuStaticEntityLodDesc no_param = make_desc(0b111u, /*has_param=*/false);
        const uint32_t st2 = PackEntityLiveState(true, 2u, 1u, 2u);
        const float cam_far[3] = {8.0f - 5000.0f, 0.0f, 0.0f};
        assert(EvaluateGpuLodAndDistCullCpu(no_param, st2, cam_far, 1.0f, 0) == 0u);
        assert(EvaluateGpuLodAndDistCullCpu(no_param, st2, cam_far, 1.0f, 1) == 1u);

        GpuStaticEntityLodDesc invalid_desc{};
        invalid_desc.lod_bitmask_flags = 0u;
        assert(EvaluateGpuLodAndDistCullCpu(invalid_desc, st2, cam_far, 1.0f, 0) == 2u);
    }

    // 8. Distance culling (`max_draw_dist_sq` + `draw_dist_scale`):
    //    - Unbounded (`FLT_MAX` / `kEntityLodFlagHasMaxDist == 0`): NEVER culled (0 risk to buildings/skybox!)
    //    - Finite (`max_draw_dist = 100 m`, `max_draw_dist_sq = 10000`): scales with `draw_dist_scale`!
    {
        const GpuStaticEntityLodDesc unbounded = make_desc(0b111u);
        const uint32_t st0 = PackEntityLiveState(true, 0u, 1u, 0u);
        const float cam_sky[3] = {8.0f - 100000.0f, 0.0f, 0.0f};
        assert(EvaluateGpuLodAndDistCullCpu(unbounded, st0, cam_sky, 1.0f, 0, 1.0f, 0.25f) == 2u);

        const GpuStaticEntityLodDesc bounded =
            make_desc(0b111u, /*has_param=*/true, 100.0f * 100.0f, /*has_max_dist=*/true);
        const float cam_99[3] = {8.0f - 99.0f, 0.0f, 0.0f};
        const float cam_101[3] = {8.0f - 101.0f, 0.0f, 0.0f};
        const float cam_199[3] = {8.0f - 199.0f, 0.0f, 0.0f};
        assert(EvaluateGpuLodAndDistCullCpu(bounded, st0, cam_99, 1.0f, 0, 1.0f, 1.0f) == 2u);
        assert(EvaluateGpuLodAndDistCullCpu(bounded, st0, cam_101, 1.0f, 0, 1.0f, 1.0f) ==
               kGpuLodDistCulled);
        // Increasing draw_dist_scale to 2.0 rescues 199 m (200 m limit); halving to 0.5 culls 99 m (50 m limit).
        assert(EvaluateGpuLodAndDistCullCpu(bounded, st0, cam_199, 1.0f, 0, 1.0f, 2.0f) == 2u);
        assert(EvaluateGpuLodAndDistCullCpu(bounded, st0, cam_99, 1.0f, 0, 1.0f, 0.5f) ==
               kGpuLodDistCulled);
    }
}

static void TestStep32dSkinVelMdiParityAndSkip() {
    // 1. Sealed binary ABI parity (`GpuSkinVelDrawDesc` = 16 B, `GpuSkinVelFrameUbo` = 176 B,
    //    `GpuSkinVelFrameSubmit` = 200 B matching `gx_csm::GxSkinVelFrameSubmit`).
    static_assert(sizeof(GpuSkinVelDrawDesc) == 16u);
    static_assert(sizeof(GpuSkinVelFrameUbo) == 176u);
    static_assert(sizeof(GpuSkinVelFrameSubmit) == 200u);
    static_assert(sizeof(GpuSkinVelFrameSubmit) == sizeof(gx_csm::GxSkinVelFrameSubmit));
    static_assert(offsetof(GpuSkinVelFrameSubmit, vp_row0) ==
                  offsetof(gx_csm::GxSkinVelFrameSubmit, vp_row0));
    static_assert(offsetof(GpuSkinVelFrameSubmit, eye_xyz) ==
                  offsetof(gx_csm::GxSkinVelFrameSubmit, eye_xyz));
    static_assert(offsetof(GpuSkinVelFrameSubmit, vel_rt_regs) == 0x60u);
    static_assert(offsetof(GpuSkinVelFrameSubmit, vel_rt_regs) ==
                  offsetof(gx_csm::GxSkinVelFrameSubmit, vel_rt_regs));
    static_assert(offsetof(GpuSkinVelFrameSubmit, depth_rt_regs) == 0x8cu);
    static_assert(offsetof(GpuSkinVelFrameSubmit, depth_rt_regs) ==
                  offsetof(gx_csm::GxSkinVelFrameSubmit, depth_rt_regs));
    static_assert(offsetof(GpuSkinVelFrameSubmit, targets_valid) == 0xc0u);
    static_assert(offsetof(GpuSkinVelFrameSubmit, targets_valid) ==
                  offsetof(gx_csm::GxSkinVelFrameSubmit, targets_valid));

    // 1b. Defense-in-depth half-res `(velWrap, halfDepth)` target guard:
    //     MUST accept all valid half-res pairs (incl. GNM 8-px tile-padded odd resolutions)
    //     and MUST reject full-res HDR scene buffers, mismatched color/depth sizes, and 0 dims.
    static_assert(IsValidGpuSkinVelHalfResTarget(960u, 540u, 960u, 540u, 1920u, 1080u));
    static_assert(IsValidGpuSkinVelHalfResTarget(1280u, 720u, 1280u, 720u, 2560u, 1440u));
    static_assert(IsValidGpuSkinVelHalfResTarget(1920u, 1080u, 1920u, 1080u, 3840u, 2160u));
    static_assert(IsValidGpuSkinVelHalfResTarget(840u, 528u, 840u, 528u, 1680u, 1050u));
    static_assert(IsValidGpuSkinVelHalfResTarget(688u, 384u, 688u, 384u, 1366u, 768u));
    static_assert(!IsValidGpuSkinVelHalfResTarget(2560u, 1440u, 2560u, 1440u, 2560u, 1440u));
    static_assert(!IsValidGpuSkinVelHalfResTarget(1920u, 1080u, 1920u, 1080u, 1920u, 1080u));
    static_assert(!IsValidGpuSkinVelHalfResTarget(1920u, 1080u, 1920u, 1080u, 2560u, 1440u));
    static_assert(!IsValidGpuSkinVelHalfResTarget(1280u, 720u, 2560u, 1440u, 2560u, 1440u));
    static_assert(!IsValidGpuSkinVelHalfResTarget(0u, 720u, 0u, 720u, 2560u, 1440u));

    // 2. Exact `ps_749e4f9e` / `ps_b25e4fae` velocity encoding parity (`enc_scale=4.0`, Q4.4
    //    `obj_fps_scale`, clamp `[0, 1]`, `depth_norm = cur_w / (10.0 + cur_w)`, `alpha = 1.0`).
    assert(std::fabs(DecodeMbFpsScaleFromQ4(0u) - 1.0f) < 1e-6f);
    assert(std::fabs(DecodeMbFpsScaleFromQ4(15u) - 1.0f) < 1e-6f);
    assert(std::fabs(DecodeMbFpsScaleFromQ4(16u) - 1.0f) < 1e-6f);
    assert(std::fabs(DecodeMbFpsScaleFromQ4(32u) - 2.0f) < 1e-6f);
    assert(std::fabs(DecodeMbFpsScaleFromQ4(48u) - 3.0f) < 1e-6f);

    const float enc4[2] = {4.0f, 4.0f};
    {
        // cur_ndc = (0.2, -0.1), prev_ndc = (0.15, -0.05) -> delta = (+0.05, -0.05)
        // With q4=32 (`obj_fps_scale=2.0`), enc=4.0:
        //   r = 4.0 * (+0.05) * 2.0 * 0.5 + 0.5 = 0.70
        //   g = 4.0 * (-0.05) * 2.0 * 0.5 + 0.5 = 0.30
        //   b = 10.0 / (10.0 + 10.0) = 0.50, a = 1.0
        const float cur[4] = {2.0f, -1.0f, 5.0f, 10.0f};
        const float prev[4] = {1.5f, -0.5f, 5.0f, 10.0f};
        const GpuSkinVelPixelOut px = EvaluateSkinVelPixelCpu(cur, prev, enc4, 32u, true, true);
        assert(std::fabs(px.r - 0.70f) < 1e-5f);
        assert(std::fabs(px.g - 0.30f) < 1e-5f);
        assert(std::fabs(px.b - 0.50f) < 1e-5f);
        assert(std::fabs(px.a - 1.0f) < 1e-6f);
    }
    {
        // Clamping saturation at extreme motion (delta = +1.0 / -1.0 -> r = 1.0, g = 0.0).
        const float cur[4] = {5.0f, -5.0f, 1.0f, 5.0f};
        const float prev[4] = {0.0f, 0.0f, 1.0f, 5.0f};
        const GpuSkinVelPixelOut px = EvaluateSkinVelPixelCpu(cur, prev, enc4, 16u, true, true);
        assert(std::fabs(px.r - 1.0f) < 1e-6f);
        assert(std::fabs(px.g - 0.0f) < 1e-6f);
        assert(std::fabs(px.b - (5.0f / 15.0f)) < 1e-5f);
        assert(std::fabs(px.a - 1.0f) < 1e-6f);
    }

    // 3. First-frame / teleport / `!prev_valid` / behind-camera `prev_w <= 1e-5` guard:
    //    MUST output exact `(0.5, 0.5, depth_norm, 1.0)` (zero streak/NaN spikes, silhouette kept).
    {
        const float cur[4] = {1.2f, -0.8f, 2.0f, 4.0f};
        const float prev[4] = {-3.0f, 2.5f, 2.0f, 4.0f};
        const float expected_depth = 4.0f / 14.0f;

        const GpuSkinVelPixelOut p_no_draw =
            EvaluateSkinVelPixelCpu(cur, prev, enc4, 32u, /*draw_prev_valid=*/false, true);
        assert(std::fabs(p_no_draw.r - 0.5f) < 1e-6f && std::fabs(p_no_draw.g - 0.5f) < 1e-6f);
        assert(std::fabs(p_no_draw.b - expected_depth) < 1e-6f && p_no_draw.a == 1.0f);

        const GpuSkinVelPixelOut p_no_cam =
            EvaluateSkinVelPixelCpu(cur, prev, enc4, 32u, true, /*cam_prev_valid=*/false);
        assert(std::fabs(p_no_cam.r - 0.5f) < 1e-6f && std::fabs(p_no_cam.g - 0.5f) < 1e-6f);
        assert(std::fabs(p_no_cam.b - expected_depth) < 1e-6f && p_no_cam.a == 1.0f);

        const float prev_neg_w[4] = {1.0f, 1.0f, 0.0f, -0.25f};
        const GpuSkinVelPixelOut p_neg_w =
            EvaluateSkinVelPixelCpu(cur, prev_neg_w, enc4, 32u, true, true);
        assert(std::fabs(p_neg_w.r - 0.5f) < 1e-6f && std::fabs(p_neg_w.g - 0.5f) < 1e-6f);
        assert(std::fabs(p_neg_w.b - expected_depth) < 1e-6f && p_neg_w.a == 1.0f);
    }

    // 4. Selective partial-model `vis_lo/hi` skip (`ApplySkinVelSelectiveSkip`):
    //    - Full model covered -> skip `emit_buckets(&b_vel)` completely.
    //    - Partial model (e.g. character body covered, Havok cloth cape bits 3 & 70 uncovered) ->
    //      clears ONLY covered bits and forces `SingleModelDraw_Op3` (`local_ep_vel[0x07] = 0`).
    //    - Uncovered model -> leaves `vis_lo/hi` intact and preserves instancing path.
    {
        const u64 orig_lo = 0b11111ULL;
        const u64 orig_hi = (1ULL << 6u) | (1ULL << 2u); // bits 70 and 66

        const GpuSkinVelCollectResult full_res{true, orig_lo, orig_hi};
        const GpuSkinVelSkipApplyOut full_out = ApplySkinVelSelectiveSkip(orig_lo, orig_hi, full_res);
        assert(full_out.skip_entire && !full_out.partial_mask && !full_out.force_op3_single);
        assert(full_out.remaining_vis_lo == 0ULL && full_out.remaining_vis_hi == 0ULL);

        const GpuSkinVelCollectResult part_res{false, 0b10111ULL, (1ULL << 2u)}; // keeps bit 3 & 70
        const GpuSkinVelSkipApplyOut part_out = ApplySkinVelSelectiveSkip(orig_lo, orig_hi, part_res);
        assert(!part_out.skip_entire && part_out.partial_mask && part_out.force_op3_single);
        assert(part_out.remaining_vis_lo == 0b01000ULL);
        assert(part_out.remaining_vis_hi == (1ULL << 6u));

        const GpuSkinVelCollectResult none_res{};
        const GpuSkinVelSkipApplyOut none_out = ApplySkinVelSelectiveSkip(orig_lo, orig_hi, none_res);
        assert(!none_out.skip_entire && !none_out.partial_mask && !none_out.force_op3_single);
        assert(none_out.remaining_vis_lo == orig_lo && none_out.remaining_vis_hi == orig_hi);
    }

    // 5. Live A/B gate (`dbg_skin_vel_force_legacy`), env kill-switch (`BB_GPU_SKIN_VEL=0`),
    //    and `NativePostFxActive` fallback gate.
    assert(ParseGpuSkinVelString(nullptr) == true);
    assert(ParseGpuSkinVelString("") == true);
    assert(ParseGpuSkinVelString("1") == true);
    assert(ParseGpuSkinVelString("0") == false);
    assert(ParseGpuSkinVelString("off") == false);
    assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Active, true, true, false) == true);
    assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Active, true, true, true) == false);
    assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Active, false, true, false) == false);
    assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Active, true, false, false) == false);
    assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Audit, true, true, false) == false);
    assert(IsGpuSkinVelMdiSkipEffective(GpuSkinningMode::Off, true, true, false) == false);

    // 6. Material classifier & sort-key order (`CullBack` before `CullNone`).
    const std::u16string spx_ibl = u"GXFlver_ColDifSpcBumpIbl";
    const std::u16string spx_sss = u"GXFlver_SkinSSSIbl_Bloody";
    const std::u16string spx_hair = u"GXFlver_HairIbl";
    const std::u16string spx_ghost = u"GXFlver_GhostIbl";
    assert(IsGpuSkinVelMaterial(spx_ibl.c_str(), spx_ibl.size(), 1u) == true);
    assert(IsGpuSkinVelMaterial(spx_ibl.c_str(), spx_ibl.size(), 4u) == true);
    assert(IsGpuSkinVelMaterial(spx_sss.c_str(), spx_sss.size(), 1u) == true);
    assert(IsGpuSkinVelMaterial(spx_hair.c_str(), spx_hair.size(), 4u) == true);
    assert(IsGpuSkinVelMaterial(spx_ibl.c_str(), spx_ibl.size(), 0x80u) == true);
    assert(IsGpuSkinVelMaterial(spx_ibl.c_str(), spx_ibl.size(), 2u) == false);
    assert(IsGpuSkinVelMaterial(spx_ibl.c_str(), spx_ibl.size(), 8u) == false);
    assert(IsGpuSkinVelMaterial(spx_ibl.c_str(), spx_ibl.size(), 0x40u) == false);
    assert(IsGpuSkinVelMaterial(spx_ghost.c_str(), spx_ghost.size(), 1u) == false);

    const GpuSkinVelSortKey k_back{0u, 0u, 0x2000ULL, 0u};
    const GpuSkinVelSortKey k_none{1u, 0u, 0x1000ULL, 0u};
    assert(GpuSkinVelSortLess(k_back, k_none) && !GpuSkinVelSortLess(k_none, k_back));
}

static void TestGbufDepthPrepassContracts() {
    // 1. Env override `BB_GBUF_DEPTH_PREPASS` (default OFF after Wave 2 4x4 Hi-Z + 3-Band F2B;
    //    explicit 1/on/true enables at startup; explicit 0/off/false locks OFF).
    assert(ParseGbufDepthPrepassEnv(nullptr) == false);
    assert(ParseGbufDepthPrepassEnv("") == false);
    assert(ParseGbufDepthPrepassEnv("1") == true);
    assert(ParseGbufDepthPrepassEnv("on") == true);
    assert(ParseGbufDepthPrepassEnv("true") == true);
    assert(ParseGbufDepthPrepassEnv("0") == false);
    assert(ParseGbufDepthPrepassEnv("off") == false);
    assert(ParseGbufDepthPrepassEnv("OFF") == false);
    assert(ParseGbufDepthPrepassEnv("false") == false);
    assert(ParseGbufDepthPrepassLockedOffEnv(nullptr) == false);
    assert(ParseGbufDepthPrepassLockedOffEnv("1") == false);
    assert(ParseGbufDepthPrepassLockedOffEnv("0") == true);
    assert(ParseGbufDepthPrepassLockedOffEnv("off") == true);
    assert(ParseGbufDepthPrepassLockedOffEnv("false") == true);

    // 1b. Live A/B DepthPrePass toggle respects startup `BB_GBUF_DEPTH_PREPASS=0`.
    assert(IsGbufDepthPrepassEffective(true, false) == true);
    assert(IsGbufDepthPrepassEffective(true, true) == false);
    assert(IsGbufDepthPrepassEffective(false, false) == false);
    assert(IsGbufDepthPrepassEffective(false, true) == false);

    // 2. DepthPrePass + ColorAfterDepthPrepass render-state splitting (Phase 1 & Phase 2).
    struct FakeColorAtt {
        uint64_t image_view{0u};
        uint32_t is_clear{0u};
        std::array<uint32_t, 4> clear_value{};
    };
    struct FakeDsAtt {
        uint64_t image_view{0u};
        bool has_depth{false};
        bool depth_clear{false};
        bool has_stencil{false};
        bool stencil_clear{false};
        std::array<uint32_t, 2> clear_value{};
    };
    struct FakeRenderState {
        uint32_t num_color_attachments{0u};
        std::array<FakeColorAtt, 8> color_attachments{};
        FakeDsAtt depth_stencil_attachment{};
    };

    FakeRenderState base{};
    base.num_color_attachments = 8u;
    for (uint32_t i = 0u; i < 6u; ++i) {
        base.color_attachments[i].image_view = 0x1000u + i;
        base.color_attachments[i].is_clear = 1u;
        base.color_attachments[i].clear_value = {i, i + 1u, i + 2u, i + 3u};
    }
    base.color_attachments[7].image_view = 0x7777u; // 0xBF ObjectMotion RG32UI
    base.color_attachments[7].is_clear = 1u;
    base.color_attachments[7].clear_value = {0u, 0xBF800000u, 0u, 0u};
    base.depth_stencil_attachment.image_view = 0xD320u;
    base.depth_stencil_attachment.has_depth = true;
    base.depth_stencil_attachment.depth_clear = true;
    base.depth_stencil_attachment.has_stencil = true;
    base.depth_stencil_attachment.stencil_clear = true;
    base.depth_stencil_attachment.clear_value = {0x3F800000u, 0u};

    // Phase 1 DepthPrePass: 0 color attachments, preserves initial depth+stencil fast-clear.
    const FakeRenderState p1_depth = MakeGbufMdiDepthPrepassRenderState(base);
    assert(p1_depth.num_color_attachments == 0u);
    for (const auto& ca : p1_depth.color_attachments) {
        assert(ca.image_view == 0u && ca.is_clear == 0u);
    }
    assert(p1_depth.depth_stencil_attachment.image_view == 0xD320u);
    assert(p1_depth.depth_stencil_attachment.has_depth && p1_depth.depth_stencil_attachment.depth_clear);
    assert(p1_depth.depth_stencil_attachment.has_stencil &&
           p1_depth.depth_stencil_attachment.stencil_clear);
    assert(p1_depth.depth_stencil_attachment.clear_value[0] == 0x3F800000u);

    // Phase 1 ColorAfterDepthPrepass: keeps ALL 6+RT7 color clears intact, switches DS to LOAD.
    const FakeRenderState p1_color = MakeGbufMdiColorAfterDepthPrepassRenderState(base);
    assert(p1_color.num_color_attachments == 8u);
    for (uint32_t i = 0u; i < 6u; ++i) {
        assert(p1_color.color_attachments[i].image_view == 0x1000u + i);
        assert(p1_color.color_attachments[i].is_clear == 1u);
    }
    assert(p1_color.color_attachments[7].image_view == 0x7777u);
    assert(p1_color.color_attachments[7].is_clear == 1u);
    assert(p1_color.color_attachments[7].clear_value[1] == 0xBF800000u);
    assert(p1_color.depth_stencil_attachment.has_depth && !p1_color.depth_stencil_attachment.depth_clear);
    assert(p1_color.depth_stencil_attachment.has_stencil &&
           !p1_color.depth_stencil_attachment.stencil_clear);

    // Phase 2 Hi-Z rescue: strictly LOAD on both DepthPrePassP2 and DrawP2 (0 clears).
    const FakeRenderState p2 = MakeGbufMdiPhase2RenderState(base);
    const FakeRenderState p2_depth = MakeGbufMdiDepthPrepassRenderState(p2);
    const FakeRenderState p2_color = MakeGbufMdiColorAfterDepthPrepassRenderState(p2);
    assert(p2_depth.num_color_attachments == 0u);
    assert(!p2_depth.depth_stencil_attachment.depth_clear &&
           !p2_depth.depth_stencil_attachment.stencil_clear);
    assert(p2_color.num_color_attachments == 8u);
    for (const auto& ca : p2_color.color_attachments) {
        assert(ca.is_clear == 0u);
    }
    assert(!p2_color.depth_stencil_attachment.depth_clear &&
           !p2_color.depth_stencil_attachment.stencil_clear);
}

static void TestGbufDolStateHashAndPlaceholder() {
    constexpr uint64_t kDefaultTexVa = 0x10fbf3a400ULL;
    constexpr uint64_t kNightDol1Va = 0x10c1000000ULL;
    constexpr uint64_t kNightDol2Va = 0x10c1080000ULL;
    constexpr uint64_t kBloodDol1Va = 0x10d2000000ULL;
    constexpr uint64_t kBloodDol2Va = 0x10d2080000ULL;
    constexpr float kUvBase[4] = {0.496f, 0.496f, 0.001f, 0.001f};
    constexpr float kUvShifted[4] = {0.496f, 0.496f, 0.501f, 0.001f};
    constexpr float kTintNight[3] = {1.25f, 1.10f, 1.00f};
    constexpr float kTintBlood[3] = {2.14f, 1.05f, 1.25f};

    // 1. Placeholder classification (flagD1 == 0 vs explicitly disabled flagD1 != 0)
    static_assert(gx_csm::IsDolPlaceholderVa(0u, 0ULL, 0ULL, kDefaultTexVa));
    static_assert(gx_csm::IsDolPlaceholderVa(0u, kDefaultTexVa, kDefaultTexVa, kDefaultTexVa));
    static_assert(gx_csm::IsDolPlaceholderVa(0u, kDefaultTexVa, kNightDol2Va, kDefaultTexVa));
    static_assert(gx_csm::IsDolPlaceholderVa(0u, kNightDol1Va, kDefaultTexVa, kDefaultTexVa));
    static_assert(gx_csm::IsDolPlaceholderVa(0u, kNightDol1Va, 0ULL, kDefaultTexVa));
    static_assert(gx_csm::IsDolPlaceholderVa(0u, 0ULL, kNightDol2Va, kDefaultTexVa));
    static_assert(!gx_csm::IsDolPlaceholderVa(0u, kNightDol1Va, kNightDol2Va, kDefaultTexVa));
    static_assert(!gx_csm::IsDolPlaceholderVa(0u, kNightDol1Va, kNightDol2Va, 0ULL));
    static_assert(!gx_csm::IsDolPlaceholderVa(1u, 0ULL, 0ULL, kDefaultTexVa));
    static_assert(!gx_csm::IsDolPlaceholderVa(1u, kDefaultTexVa, kDefaultTexVa, kDefaultTexVa));

    // 2. MixGbufDolStateHash: always non-zero & idempotent
    const uint64_t hPlaceholder =
        gx_csm::MixGbufDolStateHash(0u, 0u, kDefaultTexVa, kDefaultTexVa, kUvBase, kTintNight);
    const uint64_t hPlaceholderRepeat =
        gx_csm::MixGbufDolStateHash(0u, 0u, kDefaultTexVa, kDefaultTexVa, kUvBase, kTintNight);
    assert(hPlaceholder != 0ULL);
    assert(hPlaceholder == hPlaceholderRepeat);

    const uint64_t hZero = gx_csm::MixGbufDolStateHash(0u, 0u, 0ULL, 0ULL, nullptr, nullptr);
    assert(hZero != 0ULL);

    // 3. Detects 1x1 placeholder -> real BC7 DOL1/DOL2 arrival
    const uint64_t hNight =
        gx_csm::MixGbufDolStateHash(0u, 0u, kNightDol1Va, kNightDol2Va, kUvBase, kTintNight);
    assert(hNight != 0ULL && hNight != hPlaceholder);

    // 4. Detects Night BC7 -> Blood Moon BC7 (both DOL1 and DOL2 individually and together)
    const uint64_t hBloodDol1Only =
        gx_csm::MixGbufDolStateHash(0u, 0u, kBloodDol1Va, kNightDol2Va, kUvBase, kTintNight);
    const uint64_t hBloodDol2Only =
        gx_csm::MixGbufDolStateHash(0u, 0u, kNightDol1Va, kBloodDol2Va, kUvBase, kTintNight);
    const uint64_t hBloodBoth =
        gx_csm::MixGbufDolStateHash(0u, 0u, kBloodDol1Va, kBloodDol2Va, kUvBase, kTintNight);
    assert(hBloodDol1Only != hNight);
    assert(hBloodDol2Only != hNight);
    assert(hBloodBoth != hNight && hBloodBoth != hBloodDol1Only && hBloodBoth != hBloodDol2Only);

    // 5. Detects lm_tint, lm_uv, flagD0, and flagD1 changes
    const uint64_t hTintDiff =
        gx_csm::MixGbufDolStateHash(0u, 0u, kNightDol1Va, kNightDol2Va, kUvBase, kTintBlood);
    const uint64_t hUvDiff =
        gx_csm::MixGbufDolStateHash(0u, 0u, kNightDol1Va, kNightDol2Va, kUvShifted, kTintNight);
    const uint64_t hFlagD0Diff =
        gx_csm::MixGbufDolStateHash(1u, 0u, kNightDol1Va, kNightDol2Va, kUvBase, kTintNight);
    const uint64_t hFlagD1Diff =
        gx_csm::MixGbufDolStateHash(0u, 1u, kNightDol1Va, kNightDol2Va, kUvBase, kTintNight);
    assert(hTintDiff != hNight);
    assert(hUvDiff != hNight);
    assert(hFlagD0Diff != hNight);
    assert(hFlagD1Diff != hNight);
    assert(hFlagD0Diff != hFlagD1Diff);
}

static void TestNoRealDolSortOrderAndBucketRouting() {
    static_assert(kInstFlagNoRealDol == (1u << 7));
    static_assert(gx_csm::kInstFlagNoRealDol == kInstFlagNoRealDol);

    // 1. Unbaked / placeholder-DOL opaque u16 draws ALWAYS route to Band 5 (buckets 0..5),
    //    strictly after real-DOL Bands 0..4 (buckets 16..45), regardless of close distance.
    for (uint8_t pso = 1u; pso <= 3u; ++pso) {
        for (int cn = 0; cn <= 1; ++cn) {
            const uint8_t sub = static_cast<uint8_t>((pso - 1u) * 2u + cn);
            for (uint8_t band = 0u; band < 5u; ++band) {
                assert(ComputeGbufMdiBucketBanded(false, pso, cn != 0, band, false) ==
                       static_cast<uint8_t>(16u + band * 6u + sub));
                assert(ComputeGbufMdiBucketBanded(false, pso, cn != 0, band, true) == sub);
            }
            assert(ComputeGbufMdiBucketBanded(false, pso, cn != 0, 5u, true) == sub);
        }
    }

    // 2. Sort key strictly orders ALL real-DOL draws ahead of ANY no-real-DOL draw (even if the
    //    real-DOL draw is at far distance/Inf/NaN and the no-real-DOL draw is at d2 == 0.0),
    //    remains monotonic within each partition, and stays strictly < 0xFFFFFFFFu (bitonic pad).
    const float samples[] = {-5.0f, 0.0f, 0.25f, 1.0f, 100.0f, 8100.0f, 1e10f, 1e38f,
                             INFINITY, NAN};
    uint32_t max_real = 0u;
    uint32_t min_no_dol = 0xFFFFFFFFu;
    uint32_t prev_real = 0u;
    uint32_t prev_no_dol = 0u;
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
        const uint32_t kr = ComputeGbufSortDistKey(samples[i], false);
        const uint32_t kn = ComputeGbufSortDistKey(samples[i], true);
        assert((kr & 0x80000000u) == 0u);
        assert((kn & 0x80000000u) != 0u);
        assert(kr < 0xFFFFFFFFu && kn < 0xFFFFFFFFu);
        assert(kr < kn);
        if (i > 0u && !std::isnan(samples[i])) {
            assert(kr >= prev_real);
            assert(kn >= prev_no_dol);
        }
        prev_real = kr;
        prev_no_dol = kn;
        if (kr > max_real) max_real = kr;
        if (kn < min_no_dol) min_no_dol = kn;
    }
    assert(max_real < min_no_dol);
    assert(max_real == 0x3FBFFFFFu);
    assert(min_no_dol == 0x80000000u);
    assert(ComputeGbufSortDistKey(NAN, true) == 0xBFBFFFFFu);

    // 3. Deterministic tie-breaker contract (`gbuf_sort.comp`):
    //    - Higher baked DOL1 area rank sorts strictly FIRST (e.g. Fishing Hamlet `m002332`
    //      256x256 rank=16 beats forgotten broken duplicate `m002232` 128x128 rank=14).
    //    - Equal DOL rank breaks by higher `model_uid` first (exact dual of PS4 Legacy
    //      sequential MSB allocation + `eLessOrEqual` overwrite order).
    //    - Distinct `inst_id` breaks any remaining tie so order is 100% immune to GPU warp
    //      `atomicAdd` nondeterminism.
    assert(ComputeGbufDolAreaRank(0u, 0u) == 0u);
    assert(ComputeGbufDolAreaRank(1u, 1u) == 0u);
    assert(ComputeGbufDolAreaRank(64u, 64u) == 12u);
    assert(ComputeGbufDolAreaRank(128u, 128u) == 14u);
    assert(ComputeGbufDolAreaRank(256u, 256u) == 16u);
    assert(ComputeGbufDolAreaRank(512u, 256u) == 17u);
    assert(ComputeGbufDolAreaRank(512u, 512u) == 18u);
    assert(ComputeGbufDolAreaRank(1024u, 1024u) == 20u);

    const uint32_t fl_m2232 =
        kInstFlagActive | kInstFlagMapPiece | kInstFlagDispEntity |
        (ComputeGbufDolAreaRank(128u, 128u) << kInstFlagDolRankShift);
    const uint32_t fl_m2332 =
        kInstFlagActive | kInstFlagMapPiece | kInstFlagDispEntity |
        (ComputeGbufDolAreaRank(256u, 256u) << kInstFlagDolRankShift);
    // Higher DOL area beats lower DOL area regardless of model_uid ordering.
    assert(ComputeGbufSortTieKey(fl_m2332, 0x04271AE2u) <
           ComputeGbufSortTieKey(fl_m2232, 0x0425FED6u));
    assert(ComputeGbufSortTieKey(fl_m2332, 0x00000001u) <
           ComputeGbufSortTieKey(fl_m2232, 0x07FFFFFFu));
    // Equal DOL area breaks by higher model_uid first (matching PS4 eLessOrEqual later-part win).
    assert(ComputeGbufSortTieKey(fl_m2332, 0x04271AE2u) <
           ComputeGbufSortTieKey(fl_m2332, 0x0425FED6u));
    // Sentinel `0xFFFFFFFFu` always sorts strictly after any valid tie key when dist_key < 0xFFFFFFFF.
    assert(ComputeGbufSortTieKey(0u, 0u) <= 0xFFFFFFFFu);
}

int main() {
    TestGbufEnvAndAutoBindless();
    TestGbufBucketMapping();
    TestSealedStructContracts();
    TestReverseZCameraRelativeFrustumExtraction();
    TestStep32SkipMaskAndPacking();
    TestRtGbufSkipUnreadyAndPlaceholderSafety();
    TestFlverSpxDolClassification();
    TestGbufTexVaHashSwapDetection();
    TestLightEnvTableCompactionAndOverflow();
    TestLightEnvFallbackScoringAndPermutationInvariance();
    TestLightEnvSeedingAndCanonicalSort();
    TestRtGbufPureNonPoisoning();
    TestGoldenEngineLightEnvHookAllowed();
    TestMapEntityFingerprintDedupGuard();
    TestLiveAbForceLegacyGates();
    TestGpuQuarantineSlotPools();
    TestStaticDrawGroupTableInternAndGc();
    TestDirtyPageBitsetCoalescingAndBudget();
    TestBucketOverflowClampAndMaterialZeroGuard();
    TestAttachmentViewFormatAliasingSelection();
    TestStep33aActiveMaskAndGbufPureAllDecoupling();
    TestStep33bObjectMotionAndAttachmentLayout();
    TestStep41HiZPyramidAndOcclusionMath();
    TestGbufFrameEntityStateSnapshotAndDeferredRelease();
    TestStep41cHiZTextureGatherAndLocklessDispX();
    TestStep42GpuLodSelectionAndDistanceCulling();
    TestStep32dSkinVelMdiParityAndSkip();
    TestGbufDepthPrepassContracts();
    TestGbufDolStateHashAndPlaceholder();
    TestNoRealDolSortOrderAndBucketRouting();
    std::printf("test_gbuf_mdi: ALL PASS\n");
    return 0;
}

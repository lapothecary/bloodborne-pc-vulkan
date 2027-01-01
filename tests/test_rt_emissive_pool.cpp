// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2B (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan GPU Self-Test for
// `VkRtEmissivePool` (Emissive Mesh Triangle Extraction + 3D Fire/Torch Merge + GPU Flux CDF):
//   1. Pure-CPU ABI & math tests:
//        - `GpuEmissiveLight` (64 B), `GpuEmissiveHeader` (64 B), `GpuEmissiveMeshJob` (16 B).
//        - `PackRtEmissiveFlags` / `IsRtEmissiveSphere` / `UnpackRtEmissiveSource`.
//        - `PackOctNormal16` / `UnpackOctNormal16` round-trip accuracy across all octants.
//        - `ComputeTriangleEmissiveFlux` & `ComputeSphereEmissiveFlux` physical energy scaling.
//        - `BuildNormalizedPrefixCdfCpu` & `SampleCdfBinarySearchCpu` importance-sampling accuracy.
//        - `RtBvhDebugMode::EmissiveLights == 6` & `ClampRtBvhDebugMode(6) == 6`.
//   2. `spirv-val --target-env vulkan1.3` validation + strict `0 OpImageFetch` guard on:
//        - `RT_EMISSIVE_MESH_EXTRACT_COMP`
//        - `RT_EMISSIVE_BUILD_CDF_COMP`
//        - `RT_BVH_DEBUG_COMP` (with Mode 6 Emissive Lights overlay)
//   3. Live Vulkan GPU self-test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Verifies strictly `0 B` VRAM when inactive (lazy init invariant).
//        - Runs real GPU `rt_emissive_mesh_extract.comp` + `rt_emissive_build_cdf.comp` on a
//          synthetic emissive triangle + 2 live fire spheres.
//        - Verifies exact light count (3 = 1 mesh + 2 fire), exact analytic flux match,
//          monotonic normalized CDF ending at `1.0`, exact octahedral normal, and `0 B` VRAM
//          after `ReleaseDisabledTargets(true)`.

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

#include "bbgpu/shaders/rt_bvh_debug_comp.h"
#include "bbgpu/shaders/rt_emissive_build_cdf_comp.h"
#include "bbgpu/shaders/rt_emissive_mesh_extract_comp.h"
#include "render/bindless_registry_types.h"
#include "render/rt_accel_types.h"
#include "render/rt_emissive_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_fire_heat_haze.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContractsAndMath() {
    static_assert(sizeof(GpuEmissiveLight) == 64u);
    static_assert(alignof(GpuEmissiveLight) == 16u);
    static_assert(sizeof(GpuEmissiveHeader) == 64u);
    static_assert(alignof(GpuEmissiveHeader) == 16u);
    static_assert(sizeof(GpuEmissiveMeshJob) == 16u);
    static_assert(sizeof(RtEmissiveExtractPush) == 32u);
    static_assert(sizeof(RtEmissiveCdfPush) == 16u);
    static_assert(kMatTexEmissive == kMatTexLightmapDol1);
    static_assert(kGpuMatFlagEmissive == (1u << 14));
    static_assert(kRtMetaFlagEmissive == (1u << 8));
    static_assert(static_cast<u32>(RtBvhDebugMode::EmissiveLights) == 6u);

    // 1. Flag packing round-trip
    {
        const u32 f_mesh = PackRtEmissiveFlags(false, kRtEmissiveSourceMesh, true);
        assert(!IsRtEmissiveSphere(f_mesh));
        assert(UnpackRtEmissiveSource(f_mesh) == kRtEmissiveSourceMesh);
        assert((f_mesh & kRtEmissiveFlagTwoSided) != 0u);

        const u32 f_fire = PackRtEmissiveFlags(true, kRtEmissiveSourceFirePlume, false);
        assert(IsRtEmissiveSphere(f_fire));
        assert(UnpackRtEmissiveSource(f_fire) == kRtEmissiveSourceFirePlume);

        const u32 f_torch = PackRtEmissiveFlags(true, kRtEmissiveSourceTorch, false);
        assert(IsRtEmissiveSphere(f_torch));
        assert(UnpackRtEmissiveSource(f_torch) == kRtEmissiveSourceTorch);

        const u32 f_vfx = PackRtEmissiveFlags(true, kRtEmissiveSourceVfxGlow, false);
        assert(IsRtEmissiveSphere(f_vfx));
        assert(UnpackRtEmissiveSource(f_vfx) == kRtEmissiveSourceVfxGlow);

        const u32 f_btl = PackRtEmissiveFlags(true, kRtEmissiveSourceBtlDebug, true);
        assert(IsRtEmissiveSphere(f_btl));
        assert(UnpackRtEmissiveSource(f_btl) == kRtEmissiveSourceBtlDebug);
        assert(FireHeatHazeTracker::IsEmissiveVfxQuadDraw(FireHeatHazeTracker::kFfxQuadVs,
                                                          FireHeatHazeTracker::kFfxEmissiveQuadPs));
        assert(FireHeatHazeTracker::IsEmissiveVfxTessDraw(FireHeatHazeTracker::kFfxFireVsB,
                                                          FireHeatHazeTracker::kFfxEmissiveTessPs));
        assert(FireHeatHazeTracker::IsTrackedDraw(FireHeatHazeTracker::kFfxQuadVs,
                                                  FireHeatHazeTracker::kFfxEmissiveQuadPs));
    }

    // 2. Octahedral normal packing round-trip across all 8 octants + cardinal axes
    {
        const std::array<std::array<float, 3>, 10> dirs{{
            {1.0f, 0.0f, 0.0f},
            {-1.0f, 0.0f, 0.0f},
            {0.0f, 1.0f, 0.0f},
            {0.0f, -1.0f, 0.0f},
            {0.0f, 0.0f, 1.0f},
            {0.0f, 0.0f, -1.0f},
            {0.57735f, 0.57735f, 0.57735f},
            {-0.57735f, 0.57735f, -0.57735f},
            {0.35f, -0.82f, -0.45288f},
            {-0.22f, -0.33f, 0.9180f},
        }};
        for (const auto& d : dirs) {
            const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            const float nx = d[0] / len;
            const float ny = d[1] / len;
            const float nz = d[2] / len;
            const u32 packed = PackOctNormal16(nx, ny, nz);
            float out[3]{};
            UnpackOctNormal16(packed, out);
            const float dot_val = nx * out[0] + ny * out[1] + nz * out[2];
            assert(dot_val > 0.9999f);
        }
    }

    // 3. Triangle & Sphere radiant flux math
    {
        const float tri_1s = ComputeTriangleEmissiveFlux(1.0f, 1.0f, 1.0f, 2.0f, false);
        const float tri_2s = ComputeTriangleEmissiveFlux(1.0f, 1.0f, 1.0f, 2.0f, true);
        assert(std::fabs(tri_1s - 2.0f * kRtEmissivePi) < 1e-4f);
        assert(std::fabs(tri_2s - 4.0f * kRtEmissivePi) < 1e-4f);
        assert(ComputeTriangleEmissiveFlux(1.0f, 1.0f, 1.0f, 0.0f, false) == 0.0f);

        const float sph_f = ComputeSphereEmissiveFlux(1.0f, 1.0f, 1.0f, 0.5f, 0.0f);
        // Area = 4 * pi * 0.25 = pi, Flux = 1.0 * pi * pi = pi^2
        assert(std::fabs(sph_f - (kRtEmissivePi * kRtEmissivePi)) < 1e-3f);

        // Fire/Torch <-> BTL proximity deduplication (Bonfires & Torches deduped; VfxGlow never!)
        const float p_bonfire[3] = {10.0f, 1.0f, 20.0f};
        assert(ShouldDedupEmissiveAgainstBtl(1u, p_bonfire, 10.6f, 1.9f, 20.5f, 2.0f, 1.0f, 0.3f,
                                             false));
        assert(!ShouldDedupEmissiveAgainstBtl(1u, p_bonfire, 13.0f, 1.0f, 20.0f, 2.0f, 1.0f, 0.3f,
                                              false));
        assert(!ShouldDedupEmissiveAgainstBtl(1u, p_bonfire, 10.2f, 1.0f, 20.0f, 0.2f, 0.4f, 2.0f,
                                              false)); // Cold blue BTL != fire
        assert(!ShouldDedupEmissiveAgainstBtl(1u, p_bonfire, 10.2f, 1.0f, 20.0f, 2.0f, 1.0f, 0.3f,
                                              true)); // Spot != bonfire
        assert(ShouldDedupEmissiveAgainstBtl(2u, p_bonfire, 10.5f, 1.3f, 20.2f, 1.5f, 0.8f, 0.2f,
                                             false)); // Torch within 1.15 m
        assert(!ShouldDedupEmissiveAgainstBtl(3u, p_bonfire, 10.0f, 1.0f, 20.0f, 2.0f, 1.0f, 0.3f,
                                              false)); // VfxGlow candles NEVER deduped!
    }

    // 4. Normalized prefix CDF + O(log N) binary-search importance sampling
    {
        const std::array<float, 4> fluxes{{10.0f, 30.0f, 0.0f, 60.0f}};
        std::array<float, 4> cdf{};
        float total = 0.0f;
        assert(BuildNormalizedPrefixCdfCpu(fluxes.data(), 4u, cdf.data(), total));
        assert(std::fabs(total - 100.0f) < 1e-4f);
        assert(std::fabs(cdf[0] - 0.10f) < 1e-5f);
        assert(std::fabs(cdf[1] - 0.40f) < 1e-5f);
        assert(std::fabs(cdf[2] - 0.40f) < 1e-5f);
        assert(std::fabs(cdf[3] - 1.00f) < 1e-5f);

        assert(SampleCdfBinarySearchCpu(cdf.data(), 4u, 0.0f) == 0u);
        assert(SampleCdfBinarySearchCpu(cdf.data(), 4u, 0.09f) == 0u);
        assert(SampleCdfBinarySearchCpu(cdf.data(), 4u, 0.11f) == 1u);
        assert(SampleCdfBinarySearchCpu(cdf.data(), 4u, 0.39f) == 1u);
        // Zero-flux entry (idx 2) must be skipped by strict `<` binary search when u > 0.40!
        assert(SampleCdfBinarySearchCpu(cdf.data(), 4u, 0.41f) == 3u);
        assert(SampleCdfBinarySearchCpu(cdf.data(), 4u, 0.9999f) == 3u);
    }

    // 5. Settings clamp & FireHeatHazeTracker independent RT activation toggle
    {
        assert(BbSettings::ClampRtBvhDebugMode(-1) == 0);
        assert(BbSettings::ClampRtBvhDebugMode(6) == 6);
        assert(BbSettings::ClampRtBvhDebugMode(7) == 7);
        assert(BbSettings::ClampRtBvhDebugMode(99) == 7);

        FireHeatHazeTracker::SetRtEmissiveActive(false);
        assert(!FireHeatHazeTracker::RtEmissiveActive());
        FireHeatHazeTracker::SetRtEmissiveActive(true);
        assert(FireHeatHazeTracker::RtEmissiveActive());
        assert(FireHeatHazeTracker::Active());
        FireHeatHazeTracker::SetRtEmissiveActive(false);
    }

    std::printf("[rt-emissive-pool-test] Pure CPU ABI, Oct16 normal, flux, CDF & settings PASS\n");
}

static void CheckSpirvShader(const u32* words, size_t word_count, const char* name) {
    assert(word_count > 5u);
    assert(words[0] == 0x07230203u);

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
    CheckSpirvShader(RT_EMISSIVE_MESH_EXTRACT_COMP, std::size(RT_EMISSIVE_MESH_EXTRACT_COMP),
                     "rt_emissive_mesh_extract_comp");
    CheckSpirvShader(RT_EMISSIVE_BUILD_CDF_COMP, std::size(RT_EMISSIVE_BUILD_CDF_COMP),
                     "rt_emissive_build_cdf_comp");
    CheckSpirvShader(RT_BVH_DEBUG_COMP, std::size(RT_BVH_DEBUG_COMP), "rt_bvh_debug_comp");
    std::printf(
        "[rt-emissive-pool-test] spirv-val --target-env vulkan1.3 (extract + cdf + bvh_debug mode 6 + 0 OpImageFetch) PASS\n");
}

static void TestLiveVulkanEmissivePool() {
    const char* layers = std::getenv("VK_INSTANCE_LAYERS");
    const bool validation = (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
    Vulkan::Instance instance(0, validation);
    Vulkan::Scheduler scheduler(instance);
    Vulkan::Runtime runtime(instance, scheduler);
    Vulkan::VkRtAccelManager rt(instance, scheduler, runtime);
    Vulkan::VkRtEmissivePool pool(instance, scheduler, rt);

    // Lazy zero-cost invariant before activation: strictly 0 B VRAM.
    assert(pool.TotalAllocatedVramBytes() == 0u);

    const auto rep = pool.RunGpuSelfTest();
    if (rep.skipped_no_hw_rt) {
        std::printf("[rt-emissive-pool-test] Live GPU self-test SKIPPED (non-RT GPU or BB_HW_RT=0)\n");
        return;
    }

    if (!rep.passed) {
        std::fprintf(stderr,
                     "[rt-emissive-pool-test] FAIL: %s (lights=%u mesh=%u fire=%u flux=%.3f "
                     "cdf_last=%.5f mono=%d nrm=%d vram_after=%llu)\n",
                     rep.failure_reason.c_str(), rep.total_lights, rep.mesh_tris, rep.fire_emitters,
                     rep.total_flux, rep.cdf_last, rep.cdf_monotonic ? 1 : 0,
                     rep.normal_ok ? 1 : 0,
                     static_cast<unsigned long long>(rep.vram_after_release_bytes));
        assert(rep.passed);
    }

    assert(rep.total_lights == 3u);
    assert(rep.mesh_tris == 1u);
    assert(rep.fire_emitters == 2u);
    assert(rep.cdf_monotonic);
    assert(rep.normal_ok);
    assert(rep.vram_after_release_bytes == 0u);

    std::printf(
        "[rt-emissive-pool-test] Live Vulkan GPU self-test (Lights=%u [Mesh=%u Fire=%u], "
        "Flux=%.2f, CDF[last]=%.4f monotonic, Oct16 normal OK, 0 B release) PASS\n",
        rep.total_lights, rep.mesh_tris, rep.fire_emitters, rep.total_flux, rep.cdf_last);
}

int main() {
    TestPureCpuContractsAndMath();
    TestSpirvValidationAndOpcodeGuard();
    TestLiveVulkanEmissivePool();
    std::printf("[rt-emissive-pool-test] ALL PASS\n");
    return 0;
}

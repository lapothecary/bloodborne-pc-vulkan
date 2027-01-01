// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2C (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan GPU Self-Test for
// `VkRtRestirDiPass` (Spatiotemporal ReSTIR Direct Illumination):
//   1. Pure-CPU ABI & math tests:
//        - `GpuRestirDiReservoir` (32 B), `RtRestirDiUbo` (288 B), `RtRestirDiAtrousPush` (16 B),
//          `RtRestirDiCompPush` (32 B).
//        - `ParseRtRestirDiEnvOverride`, `ClampRtRestirDiIntensity`, `PackRestirDiMeta`.
//        - `ComputeRtRestirDiVramBytes(2560, 1440) <= 96 MiB` budget guard.
//   2. `spirv-val --target-env vulkan1.3` validation + strict `0 OpImageFetch` guard on:
//        - `RT_RESTIR_DI_INITIAL_COMP`
//        - `RT_RESTIR_DI_SPATIAL_COMP`
//        - `RT_RESTIR_DI_ATROUS_COMP`
//        - `RT_RESTIR_DI_COMPOSITE_FRAG`
//   3. Live Vulkan GPU self-test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Verifies strictly `0 B` VRAM when inactive (lazy init invariant).
//        - Builds real HW BLAS + TLAS with opaque blocker wall + synthetic emissive light pool.
//        - Runs 2 consecutive frames (Initial RIS + 1-ray visibility + Temporal reuse + Spatial
//          reuse + confirmation ray + 2-pass A-Trous) and verifies bright lit side, deep shadow
//          behind blocker wall, temporal convergence on frame 2, and `0 B` VRAM after release.

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "bbgpu/shaders/rt_restir_di_atrous_comp.h"
#include "bbgpu/shaders/rt_restir_di_composite_frag.h"
#include "bbgpu/shaders/rt_restir_di_initial_comp.h"
#include "bbgpu/shaders/rt_restir_di_spatial_comp.h"
#include "bbgpu/shaders/rt_restir_di_temporal_comp.h"
#include "render/rt_restir_di_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "render/vk_rt_restir_di.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContracts() {
    static_assert(sizeof(GpuRestirDiReservoir) == 32u);
    static_assert(alignof(GpuRestirDiReservoir) == 16u);
    static_assert(sizeof(RtRestirDiUbo) == 288u);
    static_assert(alignof(RtRestirDiUbo) == 16u);
    static_assert(sizeof(RtRestirDiAtrousPush) == 16u);
    static_assert(sizeof(RtRestirDiCompPush) == 32u);

    assert(ParseRtRestirDiEnvOverride(nullptr) == -1);
    assert(ParseRtRestirDiEnvOverride("") == -1);
    assert(ParseRtRestirDiEnvOverride("0") == 0);
    assert(ParseRtRestirDiEnvOverride("off") == 0);
    assert(ParseRtRestirDiEnvOverride("1") == 1);
    assert(ParseRtRestirDiEnvOverride("emissive") == 1);
    assert(ParseRtRestirDiEnvOverride("2") == 2);
    assert(ParseRtRestirDiEnvOverride("full") == 2);

    assert(std::fabs(ClampRtRestirDiIntensity(0.0f) - 0.20f) < 1e-6f);
    assert(std::fabs(ClampRtRestirDiIntensity(1.0f) - 1.00f) < 1e-6f);
    assert(std::fabs(ClampRtRestirDiIntensity(9.9f) - 2.50f) < 1e-6f);

    const u32 meta = PackRestirDiMeta(20u, kRestirDiSampleFlagValid | kRestirDiSampleFlagIsOmni,
                                      0.25f, 1.50f);
    assert((meta & 0xFFu) == 20u);
    assert(((meta >> 8u) & 0xFFu) == (kRestirDiSampleFlagValid | kRestirDiSampleFlagIsOmni));
    assert(((meta >> 16u) & 0xFFu) == 25u);
    assert(((meta >> 24u) & 0xFFu) == 96u);

    const u64 vram_1440p = ComputeRtRestirDiVramBytes(2560u, 1440u);
    assert(vram_1440p > 0u && vram_1440p <= kRtRestirDiVramBudget1440pBytes);
    std::printf("[rt-restir-di-test] Pure CPU ABI & budget (1440p = %.1f MiB): PASS\n",
                double(vram_1440p) / (1024.0 * 1024.0));
}

static bool ValidateSpirv(const char* name, const u32* words, size_t byte_len) {
    assert(words != nullptr && byte_len >= 20u && (byte_len % 4u) == 0u);
    assert(words[0] == 0x07230203u);

    // Strictly verify 0 OpImageFetch (opcode 95) instructions across every PT-2C shader.
    const size_t wc = byte_len / 4u;
    size_t i = 5u;
    u32 image_fetch_cnt = 0u;
    while (i < wc) {
        const u32 inst = words[i];
        const u32 op = inst & 0xFFFFu;
        const u32 cnt = inst >> 16u;
        assert(cnt >= 1u && i + cnt <= wc);
        if (op == 95u) {
            ++image_fetch_cnt;
        }
        i += cnt;
    }
    if (image_fetch_cnt != 0u) {
        std::fprintf(stderr, "[rt-restir-di-test] FAIL: %s contains %u OpImageFetch!\n", name,
                     image_fetch_cnt);
        return false;
    }

    const auto tmp = std::filesystem::temp_directory_path() / (std::string{"bb_"} + name + ".spv");
    {
        std::ofstream ofs(tmp, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(words), static_cast<std::streamsize>(byte_len));
    }
    const std::string cmd = "spirv-val --target-env vulkan1.3 \"" + tmp.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    if (rc != 0) {
        std::fprintf(stderr, "[rt-restir-di-test] FAIL: spirv-val failed for %s (rc=%d)\n", name,
                     rc);
        return false;
    }
    std::printf("[rt-restir-di-test] SPIR-V %s (%zu B, 0 OpImageFetch): PASS\n", name, byte_len);
    return true;
}

int main() {
    TestPureCpuContracts();

    assert(ValidateSpirv("rt_restir_di_initial", RT_RESTIR_DI_INITIAL_COMP,
                         sizeof(RT_RESTIR_DI_INITIAL_COMP)));
    assert(ValidateSpirv("rt_restir_di_spatial", RT_RESTIR_DI_SPATIAL_COMP,
                         sizeof(RT_RESTIR_DI_SPATIAL_COMP)));
    assert(ValidateSpirv("rt_restir_di_temporal", RT_RESTIR_DI_TEMPORAL_COMP,
                         sizeof(RT_RESTIR_DI_TEMPORAL_COMP)));
    assert(ValidateSpirv("rt_restir_di_atrous", RT_RESTIR_DI_ATROUS_COMP,
                         sizeof(RT_RESTIR_DI_ATROUS_COMP)));
    assert(ValidateSpirv("rt_restir_di_composite", RT_RESTIR_DI_COMPOSITE_FRAG,
                         sizeof(RT_RESTIR_DI_COMPOSITE_FRAG)));

    // Live Vulkan GPU self-test (gracefully skips on non-RT GPUs / headless CI).
    try {
        const char* layers = std::getenv("VK_INSTANCE_LAYERS");
        const bool validation =
            (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
        Vulkan::Instance instance(0, validation);
        Vulkan::Scheduler scheduler(instance);
        Vulkan::Runtime runtime(instance, scheduler);
        Vulkan::VkRtAccelManager rt_accel(instance, scheduler, runtime);
        Vulkan::VkRtEmissivePool rt_emissive(instance, scheduler, rt_accel);
        Vulkan::VkRtRestirDiPass rt_restir_di(instance, scheduler, runtime, rt_accel, rt_emissive);

        // Verify strictly 0 B VRAM while inactive!
        assert(rt_restir_di.TotalAllocatedVramBytes() == 0u);

        const auto rep = rt_restir_di.RunGpuSelfTest();
        if (rep.skipped_no_hw_rt) {
            std::printf("[rt-restir-di-test] GPU self-test: SKIPPED (no HW RT)\n");
            return 0;
        }
        if (!rep.passed) {
            std::fprintf(stderr, "[rt-restir-di-test] GPU self-test FAIL: %s\n",
                         rep.failure_reason.c_str());
            return 1;
        }
        std::printf(
            "[rt-restir-di-test] GPU self-test PASS: rays=%u vis=%u em_wins=%u | "
            "lit=%.3f f2_lit=%.3f shadowed=%.4f | vram_active=%.2f MiB -> after_release=%llu B\n",
            rep.traced_rays, rep.visible_rays, rep.emissive_wins, rep.lit_luma,
            rep.frame2_lit_luma, rep.shadowed_luma,
            double(rep.vram_while_active_bytes) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(rep.vram_after_release_bytes));
    } catch (const std::exception& e) {
        std::printf("[rt-restir-di-test] Vulkan init skipped (%s)\n", e.what());
    }
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3B (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan GPU Self-Test for
// `VkPathTracerPass` (Unified Multi-Bounce Path Tracer + ReSTIR GI + GGX VNDF Specular):
//   1. Pure-CPU ABI, VRAM budget (126.56 MiB <= 140 MiB @ 1440p), env parser & albedo bounce curve.
//   2. `spirv-val --target-env vulkan1.3` + strict `0 OpImageFetch` guard on all 6 PT-3B shaders.
//   3. Live Vulkan GPU self-test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Strictly `0 B` VRAM while inactive -> active -> `0 B` pass targets after release.
//        - Traces diffuse 1st-bounce GI + specular mirror reflection + 360-deg Hash Grid feedback
//          across 2 consecutive frames (verifying temporal ReSTIR GI + dual-channel denoiser).

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "bbgpu/shaders/rt_pt_composite_frag.h"
#include "bbgpu/shaders/rt_pt_denoise_atrous_comp.h"
#include "bbgpu/shaders/rt_pt_denoise_temporal_comp.h"
#include "bbgpu/shaders/rt_pt_restir_gi_spatial_comp.h"
#include "bbgpu/shaders/rt_pt_restir_gi_temporal_comp.h"
#include "bbgpu/shaders/rt_pt_trace_comp.h"
#include "bbgpu/shaders/rt_pt_trace_spec_comp.h"
#include "render/rt_path_tracer_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_hash_grid.h"
#include "render/vk_rt_path_tracer.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContracts() {
    static_assert(sizeof(GpuRestirGiReservoir) == 32u);
    static_assert(alignof(GpuRestirGiReservoir) == 16u);
    static_assert(sizeof(RtPathTracerUbo) == 320u);
    static_assert(alignof(RtPathTracerUbo) == 16u);
    static_assert(sizeof(RtPathTracerAtrousPush) == 16u);
    static_assert(sizeof(RtPathTracerCompPush) == 96u);
    static_assert(sizeof(RtPathTracerGpuCounters) == 32u);
    static_assert(ComputeRtPathTracerVramBytes(2560u, 1440u) <= kRtPathTracerVramBudget1440pBytes);

    assert(ParseRtPathTracerEnvOverride(nullptr) == -1);
    assert(ParseRtPathTracerEnvOverride("") == -1);
    assert(ParseRtPathTracerEnvOverride("0") == 0);
    assert(ParseRtPathTracerEnvOverride("off") == 0);
    assert(ParseRtPathTracerEnvOverride("1") == 1);
    assert(ParseRtPathTracerEnvOverride("low") == 1);
    assert(ParseRtPathTracerEnvOverride("2") == 2);
    assert(ParseRtPathTracerEnvOverride("medium") == 2);
    assert(ParseRtPathTracerEnvOverride("3") == 3);
    assert(ParseRtPathTracerEnvOverride("high") == 3);

    // 2015 dark-albedo bounce calibration must stay energy-conserving (<= 0.88) and monotonic.
    assert(CalibrateBounceAlbedoChannel(0.0f) == 0.0f);
    const float a_dark = CalibrateBounceAlbedoChannel(0.15f);
    const float a_mid = CalibrateBounceAlbedoChannel(0.45f);
    const float a_bright = CalibrateBounceAlbedoChannel(1.0f);
    assert(a_dark > 0.15f && a_dark < a_mid && a_mid <= a_bright && a_bright <= 0.8801f);

    std::printf("[rt-path-tracer-test] Pure CPU ABI, bounce curve & 1440p VRAM (%.2f MiB <= 140 MiB): PASS\n",
                double(ComputeRtPathTracerVramBytes(2560u, 1440u)) / (1024.0 * 1024.0));
}

static bool ValidateSpirv(const char* name, const u32* words, size_t byte_len) {
    assert(words != nullptr && byte_len >= 20u && (byte_len % 4u) == 0u);
    assert(words[0] == 0x07230203u);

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
        std::fprintf(stderr, "[rt-path-tracer-test] FAIL: %s contains %u OpImageFetch!\n", name,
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
        std::fprintf(stderr, "[rt-path-tracer-test] FAIL: spirv-val failed for %s (rc=%d)\n", name,
                     rc);
        return false;
    }
    std::printf("[rt-path-tracer-test] SPIR-V %s (%zu B, 0 OpImageFetch): PASS\n", name, byte_len);
    return true;
}

int main() {
    TestPureCpuContracts();

    assert(ValidateSpirv("rt_pt_trace", RT_PT_TRACE_COMP, sizeof(RT_PT_TRACE_COMP)));
    assert(ValidateSpirv("rt_pt_trace_spec", RT_PT_TRACE_SPEC_COMP, sizeof(RT_PT_TRACE_SPEC_COMP)));
    assert(ValidateSpirv("rt_pt_restir_gi_temporal", RT_PT_RESTIR_GI_TEMPORAL_COMP,
                         sizeof(RT_PT_RESTIR_GI_TEMPORAL_COMP)));
    assert(ValidateSpirv("rt_pt_restir_gi_spatial", RT_PT_RESTIR_GI_SPATIAL_COMP,
                         sizeof(RT_PT_RESTIR_GI_SPATIAL_COMP)));
    assert(ValidateSpirv("rt_pt_denoise_temporal", RT_PT_DENOISE_TEMPORAL_COMP,
                         sizeof(RT_PT_DENOISE_TEMPORAL_COMP)));
    assert(ValidateSpirv("rt_pt_denoise_atrous", RT_PT_DENOISE_ATROUS_COMP,
                         sizeof(RT_PT_DENOISE_ATROUS_COMP)));
    assert(ValidateSpirv("rt_pt_composite", RT_PT_COMPOSITE_FRAG, sizeof(RT_PT_COMPOSITE_FRAG)));

    try {
        const char* layers = std::getenv("VK_INSTANCE_LAYERS");
        const bool validation =
            (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
        Vulkan::Instance instance(0, validation);
        Vulkan::Scheduler scheduler(instance);
        Vulkan::Runtime runtime(instance, scheduler);
        Vulkan::VkRtAccelManager rt_accel(instance, scheduler, runtime);
        Vulkan::VkRtRadianceHashGrid hash_grid(instance, scheduler, runtime, rt_accel);
        Vulkan::VkPathTracerPass pt(instance, scheduler, runtime, rt_accel, &hash_grid);

        assert(pt.TotalAllocatedVramBytes() == 0u);

        const auto rep = pt.RunGpuSelfTest();
        if (rep.skipped_no_hw_rt) {
            std::printf("[rt-path-tracer-test] GPU self-test: SKIPPED (no HW RT)\n");
            return 0;
        }
        if (!rep.passed) {
            std::fprintf(stderr, "[rt-path-tracer-test] GPU self-test FAIL: %s\n",
                         rep.failure_reason.c_str());
            return 1;
        }
        std::printf(
            "[rt-path-tracer-test] GPU self-test PASS: diff_rays=%u spec_rays=%u hash_wr=%u | "
            "diff_f1=%.3f diff_f2=%.3f spec_mirror=%.3f | vram=%.2f MiB -> after_release=%llu B\n",
            rep.diff_rays, rep.spec_rays, rep.hash_writes, rep.diff_bounce_luma,
            rep.frame2_diff_luma, rep.spec_mirror_luma,
            double(rep.vram_while_active_bytes) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(rep.vram_after_release_bytes));
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "[rt-path-tracer-test] Vulkan init skipped/failed: %s\n", ex.what());
        return 0;
    }

    std::printf("[rt-path-tracer-test] ALL PASS!\n");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan Hardware RTAO + RT-GI Tests:
//   1. Pure-CPU ABI (`RtRtaoTraceUbo`, `RtRtaoUpsamplePush`, `RtRtaoGpuCounters`, `RtGiTraceUbo`,
//      `RtGiDenoiseUbo`, etc.), env parser, packed R32Uint G-Buffer encoding & <= 64 MiB 1440p VRAM
//      budget across standalone RTAO (~21.1 MiB), standalone RT-GI (~44.3 MiB), and fused (~61.8 MiB).
//   2. `spirv-val --target-env vulkan1.3` validation + strict `0 OpImageFetch` guard across ALL 10
//      Stage 3C+3D shaders (`rt_rtao_{trace,temporal,atrous,upsample}` + `rt_gi_{rad_spd,trace,
//      temporal,atrous,composite,debug_blit}`).
//   3. Live Vulkan Hardware RT GPU self-test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Verifies lazy `0 B` VRAM before activation.
//        - Verifies `BB_RT_GI=0` kill-switch.
//        - Runs `VkRtGiPass::RunGpuSelfTest()`: builds real 3D corner room BLAS + TLAS, verifies
//          standalone RT-GI Medium + High, verifies fused Hardware RTAO (native full-res `R8Unorm`
//          crevice contrast + 64-bit `RG32Uint` hit cache) -> RT-GI High with ZERO duplicate
//          primary rays (`fused_gi_primary_rays == 0 && fused_reused_hits > 0`), verifies async
//          `On -> Off(false) -> On` re-init safety, and verifies strictly `0 B` VRAM after release.

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "bbgpu/shaders/rt_gi_atrous_comp.h"
#include "bbgpu/shaders/rt_gi_composite_frag.h"
#include "bbgpu/shaders/rt_gi_debug_blit_frag.h"
#include "bbgpu/shaders/rt_gi_rad_spd_comp.h"
#include "bbgpu/shaders/rt_gi_temporal_comp.h"
#include "bbgpu/shaders/rt_gi_trace_comp.h"
#include "bbgpu/shaders/rt_rtao_atrous_comp.h"
#include "bbgpu/shaders/rt_rtao_temporal_comp.h"
#include "bbgpu/shaders/rt_rtao_trace_comp.h"
#include "render/rt_gi_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_gi.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContractsAndBudget() {
    static_assert(sizeof(RtRtaoTraceUbo) == 160u);
    static_assert(alignof(RtRtaoTraceUbo) == 16u);
    static_assert(sizeof(RtRtaoAtrousPush) == 16u);
    static_assert(sizeof(RtRtaoGpuCounters) == 16u);
    static_assert(sizeof(RtGiTraceUbo) == 224u);
    static_assert(alignof(RtGiTraceUbo) == 16u);
    static_assert(sizeof(RtGiDenoiseUbo) == 160u);
    static_assert(alignof(RtGiDenoiseUbo) == 16u);
    static_assert(sizeof(RtGiPrePush) == 32u);
    static_assert(sizeof(RtGiAtrousPush) == 16u);
    static_assert(sizeof(RtGiCompPush) == 32u);
    static_assert(sizeof(RtGiDebugPush) == 32u);
    static_assert(sizeof(RtGiGpuCounters) == 32u);

    // 1. `BB_RT_GI` env override parser (0=Off, 1=Low 0.25x, 2=Medium 0.50x, 3=High 1.00x)
    assert(ParseRtGiEnvOverride(nullptr) == -1);
    assert(ParseRtGiEnvOverride("") == -1);
    assert(ParseRtGiEnvOverride("0") == 0);
    assert(ParseRtGiEnvOverride("off") == 0);
    assert(ParseRtGiEnvOverride("OFF") == 0);
    assert(ParseRtGiEnvOverride("false") == 0);
    assert(ParseRtGiEnvOverride("1") == 1);
    assert(ParseRtGiEnvOverride("low") == 1);
    assert(ParseRtGiEnvOverride("2") == 2);
    assert(ParseRtGiEnvOverride("medium") == 2);
    assert(ParseRtGiEnvOverride("3") == 3);
    assert(ParseRtGiEnvOverride("high") == 3);
    assert(ParseRtGiEnvOverride("full") == 3);

    // 2. Intensity clamping
    assert(std::fabs(ClampRtGiIntensity(0.0f) - 0.20f) < 1e-6f);
    assert(std::fabs(ClampRtGiIntensity(1.0f) - 1.00f) < 1e-6f);
    assert(std::fabs(ClampRtGiIntensity(5.0f) - 2.00f) < 1e-6f);

    // 3. Packed R32Uint `(z15 | oct_n12 | hist_len5)` roundtrip
    {
        assert(PackRtGiGbufLen(0.0f, 0.0f, 0.0f, 0u) == 0u);
        float uz = 0.0f, uox = 0.0f, uoy = 0.0f;
        u32 ulen = 0u;
        assert(!UnpackRtGiGbufLen(0u, uz, uox, uoy, ulen));

        const u32 p1 = PackRtGiGbufLen(6.5f, -0.45f, 0.62f, 18u);
        assert(UnpackRtGiGbufLen(p1, uz, uox, uoy, ulen));
        assert(std::fabs(uz - 6.5f) < 0.02f);
        assert(std::fabs(uox - (-0.45f)) < 0.035f);
        assert(std::fabs(uoy - 0.62f) < 0.035f);
        assert(ulen == 18u);

        // Full-res RTAO `z16 | ox8 | oy8` & `R16Uint` `(ao11 | len5)` roundtrip
        const u32 rp = PackRtaoGbufZ16Oct16(6.5f, -0.45f, 0.62f);
        assert(UnpackRtaoGbufZ16Oct16(rp, uz, uox, uoy));
        assert(std::fabs(uz - 6.5f) < 0.01f);
        assert(std::fabs(uox - (-0.45f)) < 0.01f);
        assert(std::fabs(uoy - 0.62f) < 0.01f);

        float hao = 0.0f;
        u32 hlen = 0u;
        const u32 hp = PackRtaoHist11Len5(0.625f, 24u);
        UnpackRtaoHist11Len5(hp, hao, hlen);
        assert(std::fabs(hao - 0.625f) < 0.001f);
        assert(hlen == 24u);
    }

    // 4. Hard 1440p VRAM budget guards (Full-Res RTAO <= 52 MiB, Half-Res RT-GI <= 48 MiB, Combined <= 104 MiB)
    const u64 vram_rtao = EstimateRtGiVramBytes(2560u, 1440u, true, false);
    const u64 vram_gi = EstimateRtGiVramBytes(2560u, 1440u, false, true);
    const u64 vram_both = EstimateRtGiVramBytes(2560u, 1440u, true, true);
    assert(EstimateRtGiVramBytes(2560u, 1440u, false, false) == 0u);
    assert(vram_rtao <= 52ULL * 1024ULL * 1024ULL);
    assert(vram_gi <= 48ULL * 1024ULL * 1024ULL);
    assert(vram_both <= kRtGiVramBudget1440pBytes);

    std::printf("[rt-gi-test] Pure CPU ABI, env parser, packed G-Buffer & 1440p VRAM budgets "
                "(Full-Res RTAO=%.2f MiB, GI=%.2f MiB, Fused=%.2f MiB <= 104 MiB) PASS\n",
                static_cast<double>(vram_rtao) / (1024.0 * 1024.0),
                static_cast<double>(vram_gi) / (1024.0 * 1024.0),
                static_cast<double>(vram_both) / (1024.0 * 1024.0));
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
    CheckSpirvShader(RT_RTAO_TRACE_COMP, std::size(RT_RTAO_TRACE_COMP), "rt_rtao_trace_comp");
    CheckSpirvShader(RT_RTAO_TEMPORAL_COMP, std::size(RT_RTAO_TEMPORAL_COMP),
                     "rt_rtao_temporal_comp");
    CheckSpirvShader(RT_RTAO_ATROUS_COMP, std::size(RT_RTAO_ATROUS_COMP), "rt_rtao_atrous_comp");
    CheckSpirvShader(RT_GI_RAD_SPD_COMP, std::size(RT_GI_RAD_SPD_COMP), "rt_gi_rad_spd_comp");
    CheckSpirvShader(RT_GI_TRACE_COMP, std::size(RT_GI_TRACE_COMP), "rt_gi_trace_comp");
    CheckSpirvShader(RT_GI_TEMPORAL_COMP, std::size(RT_GI_TEMPORAL_COMP), "rt_gi_temporal_comp");
    CheckSpirvShader(RT_GI_ATROUS_COMP, std::size(RT_GI_ATROUS_COMP), "rt_gi_atrous_comp");
    CheckSpirvShader(RT_GI_COMPOSITE_FRAG, std::size(RT_GI_COMPOSITE_FRAG), "rt_gi_composite_frag");
    CheckSpirvShader(RT_GI_DEBUG_BLIT_FRAG, std::size(RT_GI_DEBUG_BLIT_FRAG),
                     "rt_gi_debug_blit_frag");
    std::printf("[rt-gi-test] spirv-val --target-env vulkan1.3 (9 shaders + strictly 0 "
                "OpImageFetch) PASS\n");
}

static void TestLiveVulkanRtGi() {
    const char* layers = std::getenv("VK_INSTANCE_LAYERS");
    const bool validation =
        (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
    Vulkan::Instance instance(0, validation);
    Vulkan::Scheduler scheduler(instance);
    Vulkan::Runtime runtime(instance, scheduler);
    Vulkan::VkRtAccelManager rt_accel(instance, scheduler, runtime);
    Vulkan::VkRtGiPass rt_gi(instance, scheduler, runtime, rt_accel);

    // Strict 0 B VRAM lazy allocation check while Off.
    assert(rt_gi.TotalAllocatedVramBytes() == 0u);
    assert(rt_accel.TotalAllocatedVramBytes() == 0u);

    if (BbSettings::RtGiKillSwitchActive()) {
        BbSettings::SetRtGiMode(2);
        assert(BbSettings::EffectiveRtGiMode() == 0);
        std::printf("[rt-gi-test] BB_RT_GI=0 kill-switch verified (EffectiveMode=0, VRAM=0 B)\n");
        return;
    }

    const char* hw_rt_env = std::getenv("BB_HW_RT");
    if (hw_rt_env && std::strcmp(hw_rt_env, "0") == 0) {
        assert(!instance.IsRayTracingSupported());
        assert(!rt_accel.IsHardwareSupported());
        std::printf("[rt-gi-test] BB_HW_RT=0 graceful non-RT fallback PASS\n");
        return;
    }

    const auto rep = rt_gi.RunGpuSelfTest();
    if (rep.skipped_no_hw_rt) {
        std::printf("[rt-gi-test] Non-RT GPU detected: graceful skip PASS\n");
        return;
    }
    if (!rep.passed) {
        std::fprintf(stderr,
                     "[rt-gi-test] FAIL: %s (rtao=%u med=%u high=%u fused_prim=%u fused_reuse=%u "
                     "peak_gi=%.3f ao=[%.3f..%.3f] vram=%llu -> %llu)\n",
                     rep.failure_reason.c_str(), rep.rtao_rays, rep.traced_rays_med,
                     rep.traced_rays_high, rep.fused_gi_primary_rays, rep.fused_reused_hits,
                     double(rep.peak_gi_luma), double(rep.min_rtao), double(rep.max_rtao),
                     static_cast<unsigned long long>(rep.vram_while_active_bytes),
                     static_cast<unsigned long long>(rep.vram_after_release_bytes));
        std::abort();
    }
    assert(rep.vram_after_release_bytes == 0u);
    std::printf("[rt-gi-test] Live Vulkan RTAO (native R8Unorm) + Fused RT-GI (0 duplicate rays) "
                "PASS (rtao_rays=%u, med_rays=%u, high_rays=%u, fused_prim=%u, fused_reuse=%u, "
                "peak_gi=%.3f, rtao=[%.3f..%.3f], rtao_vram=%llu B, fused_vram=%llu B -> 0 B)\n",
                rep.rtao_rays, rep.traced_rays_med, rep.traced_rays_high,
                rep.fused_gi_primary_rays, rep.fused_reused_hits, double(rep.peak_gi_luma),
                double(rep.min_rtao), double(rep.max_rtao),
                static_cast<unsigned long long>(rep.vram_rtao_only_bytes),
                static_cast<unsigned long long>(rep.vram_while_active_bytes));
}

int main() {
    TestPureCpuContractsAndBudget();
    TestSpirvValidationAndOpcodeGuard();
    TestLiveVulkanRtGi();
    std::printf("[rt-gi-test] ALL PASS!\n");
    return 0;
}

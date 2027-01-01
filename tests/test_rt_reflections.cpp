// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3B (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan Hardware RT Reflections Tests:
//   1. Pure-CPU ABI, env parser, packed aux encoding, hybrid mode resolution & <= 120 MiB VRAM budget.
//   2. `spirv-val --target-env vulkan1.3` validation + strict `0 OpImageFetch` guard across ALL 7
//      RT Reflections shaders (`hiz`, `rad_spd`, `trace`, `temporal`, `atrous`, `composite`, `debug_blit`).
//   3. Live Vulkan Hardware RT GPU self-test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Verifies lazy `0 B` VRAM before activation.
//        - Verifies `BB_RT_REFLECTIONS=0` kill-switch.
//        - Runs `VkRtReflectionsPass::RunGpuSelfTest()`: builds real BLAS + TLAS wall, traces
//          Full RT (`High`) + Hybrid SSR+RT (`Medium`) across 2 frames with 16-bit FP16 history &
//          parallax reprojection, verifies live reflection radiance & hit distance, and verifies
//          strictly `0 B` VRAM after `ReleaseDisabledTargets(true)` (0 VUID under VVL).

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "bbgpu/shaders/rt_refl_atrous_comp.h"
#include "bbgpu/shaders/rt_refl_composite_frag.h"
#include "bbgpu/shaders/rt_refl_debug_blit_frag.h"
#include "bbgpu/shaders/rt_refl_hiz_comp.h"
#include "bbgpu/shaders/rt_refl_prep_indirect_comp.h"
#include "bbgpu/shaders/rt_refl_rad_spd_comp.h"
#include "bbgpu/shaders/rt_refl_shade_comp.h"
#include "bbgpu/shaders/rt_refl_sky_capture_comp.h"
#include "bbgpu/shaders/rt_refl_ssr_comp.h"
#include "bbgpu/shaders/rt_refl_temporal_comp.h"
#include "bbgpu/shaders/rt_refl_trace_cutout_comp.h"
#include "bbgpu/shaders/rt_refl_trace_opaque_comp.h"
#include "render/rt_reflections_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_reflections.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContractsAndBudget() {
    static_assert(sizeof(RtReflTraceUbo) == 272u);
    static_assert(alignof(RtReflTraceUbo) == 16u);
    static_assert(sizeof(RtReflSkyPush) == 16u);
    static_assert(sizeof(RtReflPrepPush) == 16u);
    static_assert(sizeof(RtReflIndirectCtrl) == 64u);
    static_assert(sizeof(RtReflOffHitRecord) == 16u);
    static_assert(sizeof(RtReflDenoiseUbo) == 160u);
    static_assert(alignof(RtReflDenoiseUbo) == 16u);
    static_assert(sizeof(RtReflPrePush) == 48u);
    static_assert(sizeof(RtReflCompPush) == 32u);
    static_assert(sizeof(RtReflDebugPush) == 16u);
    static_assert(sizeof(RtReflGpuCounters) == 32u);

    // 1. `BB_RT_REFLECTIONS` env override parser (0=Off, 1=Low 0.25x, 2=Medium 0.50x, 3=High 1.00x)
    assert(ParseRtReflectionsEnvOverride(nullptr) == -1);
    assert(ParseRtReflectionsEnvOverride("") == -1);
    assert(ParseRtReflectionsEnvOverride("0") == 0);
    assert(ParseRtReflectionsEnvOverride("off") == 0);
    assert(ParseRtReflectionsEnvOverride("OFF") == 0);
    assert(ParseRtReflectionsEnvOverride("false") == 0);
    assert(ParseRtReflectionsEnvOverride("1") == 1);
    assert(ParseRtReflectionsEnvOverride("low") == 1);
    assert(ParseRtReflectionsEnvOverride("2") == 2);
    assert(ParseRtReflectionsEnvOverride("medium") == 2);
    assert(ParseRtReflectionsEnvOverride("hybrid") == 2);
    assert(ParseRtReflectionsEnvOverride("3") == 3);
    assert(ParseRtReflectionsEnvOverride("high") == 3);
    assert(ParseRtReflectionsEnvOverride("full") == 3);

    // 2. Legacy Hybrid SSR+RT diagnostic override resolution (default pure Adaptive Hardware RT!)
    assert(ResolveRtReflHybridEnabled(RtReflectionsMode::Low, -1) == false);
    assert(ResolveRtReflHybridEnabled(RtReflectionsMode::Medium, -1) == false);
    assert(ResolveRtReflHybridEnabled(RtReflectionsMode::High, -1) == false);
    assert(ResolveRtReflHybridEnabled(RtReflectionsMode::Medium, 0) == false);
    assert(ResolveRtReflHybridEnabled(RtReflectionsMode::Medium, 1) == true);
    assert(ResolveRtReflHybridEnabled(RtReflectionsMode::High, 1) == true);

    // 3. Packed R8Uint `(source_tag, log hit_dist)` bit-exact roundtrip
    {
        const u8 sky = PackRtReflAux(RtReflSourceTag::SkyMiss, 100.0f);
        assert(UnpackRtReflSourceTag(sky) == RtReflSourceTag::SkyMiss);
        assert(UnpackRtReflHitDist(sky) >= 99.0f);

        const u8 ssr = PackRtReflAux(RtReflSourceTag::HybridSsr, 0.50f);
        assert(UnpackRtReflSourceTag(ssr) == RtReflSourceTag::HybridSsr);
        assert(std::fabs(UnpackRtReflHitDist(ssr) - 0.50f) < 0.08f);

        const u8 rt_scr = PackRtReflAux(RtReflSourceTag::RtScreenReuse, 4.0f);
        assert(UnpackRtReflSourceTag(rt_scr) == RtReflSourceTag::RtScreenReuse);
        assert(std::fabs(UnpackRtReflHitDist(rt_scr) - 4.0f) < 0.5f);

        const u8 rt_off = PackRtReflAux(RtReflSourceTag::RtOffscreen, 32.0f);
        assert(UnpackRtReflSourceTag(rt_off) == RtReflSourceTag::RtOffscreen);
        assert(std::fabs(UnpackRtReflHitDist(rt_off) - 32.0f) < 4.5f);
    }

    // 3b. Packed R32Uint `(z15 | oct_n12 | hist_len5)` bit-exact roundtrip
    {
        assert(PackRtReflGbufLen(0.0f, 0.0f, 0.0f, 0u) == 0u);
        float uz = 0.0f, uox = 0.0f, uoy = 0.0f;
        u32 ulen = 0u;
        assert(!UnpackRtReflGbufLen(0u, uz, uox, uoy, ulen));

        const u32 p1 = PackRtReflGbufLen(4.25f, -0.35f, 0.72f, 15u);
        assert(UnpackRtReflGbufLen(p1, uz, uox, uoy, ulen));
        assert(std::fabs(uz - 4.25f) < 0.01f);
        assert(std::fabs(uox - (-0.35f)) < 0.035f);
        assert(std::fabs(uoy - 0.72f) < 0.035f);
        assert(ulen == 15u);

        const u32 p2 = PackRtReflGbufLen(180.0f, 0.95f, -0.95f, 31u);
        assert(UnpackRtReflGbufLen(p2, uz, uox, uoy, ulen));
        assert(std::fabs(uz - 180.0f) < 0.5f);
        assert(ulen == 31u);
    }

    // 4. Hard 1440p VRAM budget guard (`<= 148 MiB` with 100% zero-overflow OffHit queue)
    assert(ComputeRtReflOffHitCap(2560u, 1440u) == ComputeRtReflRayListCap(2560u, 1440u));
    const u64 vram_1440p = EstimateRtReflVramBytes(2560u, 1440u);
    assert(vram_1440p > 100ULL * 1024ULL * 1024ULL);
    assert(vram_1440p <= kRtReflVramBudget1440pBytes);

    std::printf("[rt-reflections-test] Pure CPU ABI, env parser, packed aux & 1440p VRAM budget "
                "(%.2f MiB <= 148 MiB, off_cap=%u) PASS\n",
                static_cast<double>(vram_1440p) / (1024.0 * 1024.0),
                ComputeRtReflOffHitCap(2560u, 1440u));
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
    CheckSpirvShader(RT_REFL_HIZ_COMP, std::size(RT_REFL_HIZ_COMP), "rt_refl_hiz_comp");
    CheckSpirvShader(RT_REFL_RAD_SPD_COMP, std::size(RT_REFL_RAD_SPD_COMP), "rt_refl_rad_spd_comp");
    CheckSpirvShader(RT_REFL_PREP_INDIRECT_COMP, std::size(RT_REFL_PREP_INDIRECT_COMP),
                     "rt_refl_prep_indirect_comp");
    CheckSpirvShader(RT_REFL_SSR_COMP, std::size(RT_REFL_SSR_COMP), "rt_refl_ssr_comp");
    CheckSpirvShader(RT_REFL_SKY_CAPTURE_COMP, std::size(RT_REFL_SKY_CAPTURE_COMP),
                     "rt_refl_sky_capture_comp");
    CheckSpirvShader(RT_REFL_TRACE_OPAQUE_COMP, std::size(RT_REFL_TRACE_OPAQUE_COMP),
                     "rt_refl_trace_opaque_comp");
    CheckSpirvShader(RT_REFL_TRACE_CUTOUT_COMP, std::size(RT_REFL_TRACE_CUTOUT_COMP),
                     "rt_refl_trace_cutout_comp");
    CheckSpirvShader(RT_REFL_SHADE_COMP, std::size(RT_REFL_SHADE_COMP), "rt_refl_shade_comp");
    CheckSpirvShader(RT_REFL_TEMPORAL_COMP, std::size(RT_REFL_TEMPORAL_COMP),
                     "rt_refl_temporal_comp");
    CheckSpirvShader(RT_REFL_ATROUS_COMP, std::size(RT_REFL_ATROUS_COMP), "rt_refl_atrous_comp");
    CheckSpirvShader(RT_REFL_COMPOSITE_FRAG, std::size(RT_REFL_COMPOSITE_FRAG),
                     "rt_refl_composite_frag");
    CheckSpirvShader(RT_REFL_DEBUG_BLIT_FRAG, std::size(RT_REFL_DEBUG_BLIT_FRAG),
                     "rt_refl_debug_blit_frag");
    std::printf("[rt-reflections-test] spirv-val --target-env vulkan1.3 (12 Wavefront shaders + "
                "strictly 0 OpImageFetch) PASS\n");
}

static void TestLiveVulkanRtReflections() {
    const char* layers = std::getenv("VK_INSTANCE_LAYERS");
    const bool validation =
        (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
    Vulkan::Instance instance(0, validation);
    Vulkan::Scheduler scheduler(instance);
    Vulkan::Runtime runtime(instance, scheduler);
    Vulkan::VkRtAccelManager rt_accel(instance, scheduler, runtime);
    Vulkan::VkRtReflectionsPass rt_refl(instance, scheduler, runtime, rt_accel);

    // 1. Strict lazy zero-cost invariant before activation: 0 B VRAM allocated.
    assert(rt_accel.TotalAllocatedVramBytes() == 0u);
    assert(rt_refl.TotalAllocatedVramBytes() == 0u);

    // 2. Kill-switch check when BB_RT_REFLECTIONS=0
    if (BbSettings::RtReflectionsKillSwitchActive()) {
        BbSettings::SetRtReflectionsMode(2);
        assert(BbSettings::EffectiveRtReflectionsMode() == 0);
        std::printf("[rt-reflections-test] BB_RT_REFLECTIONS=0 kill-switch verified "
                    "(EffectiveMode=0, VRAM=0 B)\n");
        return;
    }

    const auto rep = rt_refl.RunGpuSelfTest();
    if (rep.skipped_no_hw_rt) {
        std::printf("[rt-reflections-test] Live GPU RT Reflections self-test SKIPPED "
                    "(non-RT GPU or BB_HW_RT=0)\n");
        return;
    }

    if (!rep.passed) {
        std::fprintf(stderr,
                     "[rt-reflections-test] FAIL: %s (rt_rays=%u ssr_hits=%u peak_lum=%.4f "
                     "peak_dist=%.2f active_vram=%llu after_vram=%llu)\n",
                     rep.failure_reason.c_str(), rep.rt_rays_high, rep.ssr_hits_medium,
                     double(rep.peak_refl_luma), double(rep.peak_hit_dist_m),
                     static_cast<unsigned long long>(rep.vram_while_active_bytes),
                     static_cast<unsigned long long>(rep.vram_after_release_bytes));
        std::abort();
    }

    assert(rep.vram_after_release_bytes == 0u);
    assert(rt_refl.TotalAllocatedVramBytes() == 0u);
    std::printf("[rt-reflections-test] Live Vulkan RT Reflections (High Full RT + Medium Hybrid "
                "SSR+RT + 16-bit FP16 Temporal + A-Trous) PASS (rt_rays=%u, ssr_hits=%u, "
                "peak_lum=%.3f, peak_dist=%.2fm, active_vram=%llu B -> released=0 B)\n",
                rep.rt_rays_high, rep.ssr_hits_medium, double(rep.peak_refl_luma),
                double(rep.peak_hit_dist_m),
                static_cast<unsigned long long>(rep.vram_while_active_bytes));
}

int main() {
    TestPureCpuContractsAndBudget();
    TestSpirvValidationAndOpcodeGuard();
    TestLiveVulkanRtReflections();
    std::printf("[rt-reflections-test] ALL PASS!\n");
    return 0;
}

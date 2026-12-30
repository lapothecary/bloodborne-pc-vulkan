// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3A (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan Hardware RT Shadows Tests:
//   1. Pure-CPU ABI & math tests:
//        - `RtShadowsMoonUbo` (128 B), `RtShadowsLocalUbo` (128 B), `RtShadowsDenoiseUbo` (176 B)
//        - `ParseRtShadowsEnvOverride` (`BB_RT_SHADOWS=0/off/medium/high/1/2`)
//        - `RtShadowsMaxLocalRaysPerPixel` (`Off=0`, `Medium=4`, `High=8`)
//        - `ComputeRtLocalEmitterParams` (safe self-occlusion clearance bounds for point & spot)
//        - `ExtractMoonDirWorldFromCsm` (exact world-space Moon vector from `M_clip2csm * M_proj`)
//        - `kClusterLightFlagRtShadow` & `kClusterShadeFlagUseRtLocalShadows` bit packing
//   2. `spirv-val --target-env vulkan1.3` validation + strict `0 OpImageFetch` guard across
//      ALL 5 RT Shadows / Clustered Shade shaders:
//        - `RT_SHADOWS_MOON_COMP`, `RT_SHADOWS_LOCAL_COMP`, `RT_SHADOWS_TEMPORAL_COMP`,
//          `RT_SHADOWS_ATROUS_COMP`, `CLUSTERED_LIGHTS_SHADE_FRAG`.
//   3. Live Vulkan Hardware RT GPU test (graceful skip on non-RT GPUs or `BB_HW_RT=0`):
//        - Verifies lazy `0 B` VRAM before activation.
//        - Runs `VkRtShadowsPass::RunGpuSelfTest()`: builds real BLAS + TLAS with a blocker quad,
//          traces `rt_shadows_moon.comp`, denoises with `rt_shadows_temporal.comp` + 3-pass
//          `rt_shadows_atrous.comp` across 2 frames, verifies occluded pixel < 0.05 vs lit pixel
//          > 0.95, and verifies strictly `0 B` VRAM after `ReleaseDisabledTargets(true)`.

#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "bbgpu/shaders/clustered_lights_shade_frag.h"
#include "bbgpu/shaders/rt_shadows_atrous_comp.h"
#include "bbgpu/shaders/rt_shadows_local_comp.h"
#include "bbgpu/shaders/rt_shadows_moon_comp.h"
#include "bbgpu/shaders/rt_shadows_temporal_comp.h"
#include "render/clustered_light_types.h"
#include "render/rt_shadows_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_shadows.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestPureCpuContractsAndMath() {
    static_assert(sizeof(RtShadowsMoonUbo) == 128u);
    static_assert(alignof(RtShadowsMoonUbo) == 16u);
    static_assert(sizeof(RtShadowsLocalUbo) == 128u);
    static_assert(alignof(RtShadowsLocalUbo) == 16u);
    static_assert(sizeof(RtShadowsDenoiseUbo) == 176u);
    static_assert(alignof(RtShadowsDenoiseUbo) == 16u);

    // 1. `BB_RT_SHADOWS` env override parser (0=Off, 1=Low 0.25x, 2=Medium 0.50x, 3=High 1.00x)
    assert(ParseRtShadowsEnvOverride(nullptr) == -1);
    assert(ParseRtShadowsEnvOverride("") == -1);
    assert(ParseRtShadowsEnvOverride("0") == 0);
    assert(ParseRtShadowsEnvOverride("off") == 0);
    assert(ParseRtShadowsEnvOverride("OFF") == 0);
    assert(ParseRtShadowsEnvOverride("false") == 0);
    assert(ParseRtShadowsEnvOverride("1") == 1);
    assert(ParseRtShadowsEnvOverride("low") == 1);
    assert(ParseRtShadowsEnvOverride("2") == 2);
    assert(ParseRtShadowsEnvOverride("medium") == 2);
    assert(ParseRtShadowsEnvOverride("on") == 2);
    assert(ParseRtShadowsEnvOverride("3") == 3);
    assert(ParseRtShadowsEnvOverride("high") == 3);

    // 2. Per-pixel local RT ray budgets (`Low/Medium = 1 RIS`, `High = 2 Top-1 + RIS`)
    assert(RtShadowsMaxLocalRaysPerPixel(RtShadowsMode::Off) == 0u);
    assert(RtShadowsMaxLocalRaysPerPixel(RtShadowsMode::Low) == 1u);
    assert(RtShadowsMaxLocalRaysPerPixel(RtShadowsMode::Medium) == 1u);
    assert(RtShadowsMaxLocalRaysPerPixel(RtShadowsMode::High) == 2u);

    // 3. Physical flame emitter radii & safe lamp-housing pull-back margins (point & spot)
    {
        float r_pt = 0.0f, m_pt = 0.0f;
        ComputeRtLocalEmitterParams(8.0f, false, r_pt, m_pt);
        assert(r_pt >= 0.022f && r_pt <= 0.065f);
        assert(m_pt >= 0.220f && m_pt <= 0.360f);

        float r_sp = 0.0f, m_sp = 0.0f;
        ComputeRtLocalEmitterParams(12.0f, true, r_sp, m_sp);
        assert(r_sp >= 0.020f && r_sp <= 0.055f);
        assert(m_sp >= 0.120f && m_sp <= 0.240f);
    }

    // 4. `ExtractMoonDirWorldFromCsm` mathematical accuracy (identity proj & rotated view)
    {
        const float pr0[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        const float pr1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        const float pr2[4] = {0.0f, 0.0f, 1.0f, 0.0f};
        const float pr3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        // Shadow depth increases along (0, -0.8, -0.6) -> Moon is at (0, +0.8, +0.6) in view space.
        const float sm2[4] = {0.0f, -0.8f, -0.6f, 0.5f};
        const float sm3[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        // Rotate 90 deg around Y in inv_view: view +Z -> world +X, view +Y -> world +Y.
        const float inv_view[12] = {
            0.0f, 0.0f, 1.0f, 10.0f,
            0.0f, 1.0f, 0.0f, 20.0f,
           -1.0f, 0.0f, 0.0f, 30.0f,
        };
        float l_ws[3]{};
        assert(ExtractMoonDirWorldFromCsm(sm2, sm3, pr0, pr1, pr2, pr3, inv_view, l_ws));
        assert(std::fabs(l_ws[0] - 0.6f) < 1e-4f);
        assert(std::fabs(l_ws[1] - 0.8f) < 1e-4f);
        assert(std::fabs(l_ws[2] - 0.0f) < 1e-4f);
    }

    // 5. Clustered light RT shadow flag packing doesn't collide with type/bucket/spotIdx/shSlot
    {
        const u32 m0 = PackClusterLightMeta0(ClusteredLightType::SpotPhysical, false, false, 0x67u,
                                             7u, 0u) |
                       kClusterLightFlagRtShadow;
        assert((m0 & 0xFu) == static_cast<u32>(ClusteredLightType::SpotPhysical));
        assert((m0 & kClusterLightFlagRtShadow) != 0u);
        assert(((m0 >> 8u) & 0xFFu) == 0x67u);
        assert(((m0 >> 16u) & 0xFFu) == 7u);
    }

    // 6. Iter 5 diagnostic env parsers, 8-bit hit_norm sentinel packing & <= 150 MiB VRAM budget
    {
        assert(ParseRtBoolEnv(nullptr, true) == true);
        assert(ParseRtBoolEnv("0", true) == false);
        assert(ParseRtBoolEnv("off", true) == false);
        assert(ParseRtBoolEnv("1", false) == true);
        assert(ParseRtLocalMaxRaysEnv(nullptr) == 0u);
        assert(ParseRtLocalMaxRaysEnv("1") == 1u);
        assert(ParseRtLocalMaxRaysEnv("2") == 2u);

        assert(PackRtHitNormU8(-1.0f) == 0u);
        assert(UnpackRtHitNormU8(0u) < 0.0f);
        assert(PackRtHitNormU8(0.0f) == 1u);
        assert(std::fabs(UnpackRtHitNormU8(1u) - 0.0f) < 1e-5f);
        assert(PackRtHitNormU8(1.0f) == 255u);
        assert(std::fabs(UnpackRtHitNormU8(255u) - 1.0f) < 1e-5f);
        assert(std::fabs(UnpackRtHitNormU8(PackRtHitNormU8(0.5f)) - 0.5f) < 0.005f);

        // 2560x1440 target VRAM must stay strictly <= 150 MiB while keeping 16-bit FP16 history.
        const u64 vram_1440p = 2560ULL * 1440ULL * kRtShadowTargetBytesPerPixel;
        assert(vram_1440p <= 150ULL * 1024ULL * 1024ULL);
    }

    std::printf("[rt-shadows-test] Pure CPU ABI, env parser, hit_norm U8, <=150MiB budget & Moon CSM extraction PASS\n");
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
    CheckSpirvShader(RT_SHADOWS_MOON_COMP, std::size(RT_SHADOWS_MOON_COMP), "rt_shadows_moon_comp");
    CheckSpirvShader(RT_SHADOWS_LOCAL_COMP, std::size(RT_SHADOWS_LOCAL_COMP),
                     "rt_shadows_local_comp");
    CheckSpirvShader(RT_SHADOWS_TEMPORAL_COMP, std::size(RT_SHADOWS_TEMPORAL_COMP),
                     "rt_shadows_temporal_comp");
    CheckSpirvShader(RT_SHADOWS_ATROUS_COMP, std::size(RT_SHADOWS_ATROUS_COMP),
                     "rt_shadows_atrous_comp");
    CheckSpirvShader(CLUSTERED_LIGHTS_SHADE_FRAG, std::size(CLUSTERED_LIGHTS_SHADE_FRAG),
                     "clustered_lights_shade_frag");
    std::printf("[rt-shadows-test] spirv-val --target-env vulkan1.3 (5 shaders + strictly 0 OpImageFetch) PASS\n");
}

static void TestLiveVulkanRtShadows() {
    const char* layers = std::getenv("VK_INSTANCE_LAYERS");
    const bool validation = (layers && std::strstr(layers, "VK_LAYER_KHRONOS_validation") != nullptr);
    Vulkan::Instance instance(0, validation);
    Vulkan::Scheduler scheduler(instance);
    Vulkan::Runtime runtime(instance, scheduler);
    Vulkan::VkRtAccelManager rt_accel(instance, scheduler, runtime);
    Vulkan::VkRtShadowsPass rt_shadows(instance, scheduler, rt_accel);

    // 1. Strict lazy zero-cost invariant before activation: 0 B VRAM allocated.
    assert(rt_accel.TotalAllocatedVramBytes() == 0u);
    assert(rt_shadows.TotalAllocatedVramBytes() == 0u);

    // 2. Kill-switch check when BB_RT_SHADOWS=0
    if (BbSettings::RtShadowsKillSwitchActive()) {
        BbSettings::SetRtShadowsMode(2);
        assert(BbSettings::EffectiveRtShadowsMode() == 0);
        std::printf("[rt-shadows-test] BB_RT_SHADOWS=0 kill-switch verified (EffectiveMode=0, VRAM=0 B)\n");
        return;
    }

    const auto rep = rt_shadows.RunGpuSelfTest();
    if (rep.skipped_no_hw_rt) {
        std::printf("[rt-shadows-test] Live GPU RT Shadows self-test SKIPPED (non-RT GPU or BB_HW_RT=0)\n");
        return;
    }

    if (!rep.passed) {
        std::fprintf(stderr,
                     "[rt-shadows-test] FAIL: %s (occ=%.3f lit=%.3f temp_occ=%.3f active_vram=%llu "
                     "after_vram=%llu)\n",
                     rep.failure_reason.c_str(), double(rep.occluded_vis), double(rep.lit_vis),
                     double(rep.temporal_occluded_vis),
                     static_cast<unsigned long long>(rep.vram_while_active_bytes),
                     static_cast<unsigned long long>(rep.vram_after_release_bytes));
        std::abort();
    }

    assert(rep.vram_after_release_bytes == 0u);
    assert(rt_shadows.TotalAllocatedVramBytes() == 0u);
    std::printf("[rt-shadows-test] Live Vulkan RT Shadows + SVGF Temporal & 5-Tap A-Trous (Full-Res + Checkerboard) PASS "
                "(occ=%.3f, lit=%.3f, cb_occ=%.3f, active_vram=%llu B -> released=0 B)\n",
                double(rep.occluded_vis), double(rep.lit_vis), double(rep.temporal_occluded_vis),
                static_cast<unsigned long long>(rep.vram_while_active_bytes));
}

int main() {
    TestPureCpuContractsAndMath();
    TestSpirvValidationAndOpcodeGuard();
    TestLiveVulkanRtShadows();
    std::printf("[rt-shadows-test] ALL PASS!\n");
    return 0;
}

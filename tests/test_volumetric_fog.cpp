// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 (v1.3.9-beta): Unit, SPIR-V Validation & Live Vulkan Compute Tests for
// Native Volumetric Froxel Fog (`VkVolumetricFog`):
//   1. Froxel grid sizing (`160x90x64` normal vs `128x72x64` tight VRAM), ABI `static_assert`s,
//      and art-direction tuning bounds (`Off = 0`, conservative Mie `g in [0.55, 0.65]`).
//   2. Logarithmic Z-slice monotonicity, exact midpoint alignment (`w = (iz + 0.5) / 64`), and
//      exact inverse round-trip across `[0.25m, 120m]`.
//   3. Henyey-Greenstein phase normalization (numeric spherical integral == 1.0) & forward peak,
//      analytic exponential transmittance energy conservation (`T in (0, 1]`), zero-density
//      identity (`inscatter == 0, T == 1`), and step-subdivision invariance.
//   4. `spirv-val --target-env vulkan1.3` validation of ALL 3 shaders:
//        `VOLUMETRIC_FOG_INJECT_COMP`, `VOLUMETRIC_FOG_INTEGRATE_COMP`, `VOLUMETRIC_FOG_APPLY_FRAG`
//      plus strict proxy-safety opcode guard (`0 OpImageFetch`, `>= 2 OpImageSampleExplicitLod`)
//      on `VOLUMETRIC_FOG_APPLY_FRAG`.
//   5. Live Vulkan 1.3 compute dispatch & readback via `VkVolumetricFog`:
//        - Lazy allocation check (`0 B` VRAM before first activation)
//        - Zero-density identity across all 64 slices (`inscatter == 0, T == 1.0`)
//        - Positive-density `Subtle` & `Atmospheric` energy conservation (`0 < T <= 1`, monotonic,
//          finite positive inscatter, `Atmospheric` denser than `Subtle`)
//        - Clean VRAM reclaim via `ReleaseDisabledTargets()` when switched back to `Off`.

#include <algorithm>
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

#include "bbgpu/shaders/volumetric_fog_apply_frag.h"
#include "bbgpu/shaders/volumetric_fog_inject_comp.h"
#include "bbgpu/shaders/volumetric_fog_integrate_comp.h"
#include "bbgpu/shaders/volumetric_fog_resolve_comp.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_volumetric_fog.h"
#include "render/volumetric_fog_types.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"

using namespace Vulkan;

static void TestGridProfileAbiAndArtTuning() {
    const auto full = ComputeVolumetricFogGridProfile(false);
    const auto tight = ComputeVolumetricFogGridProfile(true);
    assert(!full.tight_vram && full.width == 160u && full.height == 90u && full.depth == 64u);
    assert(tight.tight_vram && tight.width == 128u && tight.height == 72u && tight.depth == 64u);
    assert(full.bytes_per_volume == 160ull * 90ull * 64ull * 8ull);
    assert(full.total_vram_bytes == full.bytes_per_volume * 3ull);
    assert(tight.total_vram_bytes < full.total_vram_bytes);
    assert(tight.total_vram_bytes < 16ull * 1024ull * 1024ull);

    static_assert(sizeof(VolFogSceneState) == 96u);
    static_assert(alignof(VolFogSceneState) == 16u);
    static_assert(sizeof(VolFogUbo) == 256u);
    static_assert(alignof(VolFogUbo) == 16u);
    static_assert(sizeof(VolFogApplyPushConstants) == 32u);
    static_assert(alignof(VolFogApplyPushConstants) == 16u);

    const auto off_art = ComputeVolFogArtTuning(0);
    assert(off_art.sigma_base == 0.0f && off_art.dir_gain == 0.0f && off_art.local_gain == 0.0f);

    const auto subtle = ComputeVolFogArtTuning(1, 1.0f);
    const auto atmos = ComputeVolFogArtTuning(2, 1.0f);
    const auto atmos_200 = ComputeVolFogArtTuning(2, 2.0f);
    const auto atmos_300 = ComputeVolFogArtTuning(2, 3.0f);
    const auto atmos_0 = ComputeVolFogArtTuning(2, 0.0f);
    assert(subtle.sigma_base > 0.0f && atmos.sigma_base > subtle.sigma_base);
    assert(subtle.dir_gain > 0.0f && atmos.dir_gain > subtle.dir_gain);
    assert(subtle.local_gain > 0.0f && atmos.local_gain > subtle.local_gain);
    // Linear density scaling contract (0..300%): 0% -> 0 sigma, 200%/300% scale sigma_base linearly
    // without quadratically blowing up scattering albedo gains.
    assert(atmos_0.sigma_base == 0.0f);
    assert(std::fabs(atmos_200.sigma_base - 2.0f * atmos.sigma_base) < 1e-6f);
    assert(std::fabs(atmos_300.sigma_base - 3.0f * atmos.sigma_base) < 1e-6f);
    assert(std::fabs(atmos_200.dir_gain - atmos.dir_gain) < 1e-6f);
    assert(std::fabs(atmos_300.dir_gain - atmos.dir_gain) < 1e-6f);
    assert(std::fabs(atmos_200.local_gain - atmos.local_gain) < 1e-6f);
    assert(std::fabs(atmos_300.local_gain - atmos.local_gain) < 1e-6f);
    assert(subtle.ambient_gain >= 0.45f && atmos.ambient_gain >= subtle.ambient_gain);
    assert(subtle.mie_g >= 0.55f && subtle.mie_g <= 0.65f);
    assert(atmos.mie_g >= 0.55f && atmos.mie_g <= 0.65f);
    assert(subtle.temporal_blend >= 0.85f && subtle.temporal_blend <= 0.94f);

    std::printf("[volumetric-fog-test] Grid profile, ABI & art tuning PASS\n");
}

static void TestLogarithmicSlicesAndPhase() {
    const VolumetricFogDepthParams dp = ComputeVolFogDepthParams(0.25f, 120.0f);
    assert(std::fabs(dp.near_z - 0.25f) < 1e-6f);
    assert(std::fabs(dp.far_z - 120.0f) < 1e-5f);
    assert(std::fabs(dp.log_ratio * dp.inv_log_ratio - 1.0f) < 1e-6f);

    float prev_back = dp.near_z;
    for (u32 iz = 0u; iz < kVolFogSlicesZ; ++iz) {
        float zf = 0.0f, zm = 0.0f, zb = 0.0f;
        ComputeVolFogSliceBounds(iz, kVolFogSlicesZ, dp, zf, zm, zb);
        assert(std::fabs(zf - prev_back) < 1e-4f);
        assert(zf < zm && zm < zb);
        // Exact alignment with 3D texture texel center `w = (iz + 0.5) / 64`:
        const float w_mid = ComputeVolFogDepthToW(zm, dp);
        const float expected_w = (static_cast<float>(iz) + 0.5f) / static_cast<float>(kVolFogSlicesZ);
        assert(std::fabs(w_mid - expected_w) < 1e-5f);
        assert(std::fabs(ComputeVolFogWToDepth(w_mid, dp) - zm) < 1e-3f);
        prev_back = zb;
    }
    assert(std::fabs(prev_back - dp.far_z) < 1e-3f);
    assert(ComputeVolFogDepthToW(0.05f, dp) == 0.0f);
    assert(ComputeVolFogDepthToW(500.0f, dp) == 1.0f);

    // Henyey-Greenstein spherical normalization: integral_{-1}^{1} 2*pi * P(mu, g) dmu == 1.0.
    constexpr int kSteps = 2048;
    constexpr float kTwoPi = 6.2831853071795864769f;
    for (float g : {0.0f, 0.45f, 0.60f, 0.65f}) {
        double sum = 0.0;
        const double dmu = 2.0 / static_cast<double>(kSteps);
        for (int i = 0; i < kSteps; ++i) {
            const float mu = static_cast<float>(-1.0 + (static_cast<double>(i) + 0.5) * dmu);
            sum += static_cast<double>(HenyeyGreensteinPhase(mu, g)) * dmu;
        }
        const double integral = sum * kTwoPi;
        assert(std::fabs(integral - 1.0) < 1e-3);
    }
    // Forward peak > side > backward for positive Mie g:
    assert(HenyeyGreensteinPhase(1.0f, 0.60f) > HenyeyGreensteinPhase(0.0f, 0.60f));
    assert(HenyeyGreensteinPhase(0.0f, 0.60f) > HenyeyGreensteinPhase(-1.0f, 0.60f));

    std::printf("[volumetric-fog-test] Logarithmic Z slices & Henyey-Greenstein phase PASS\n");
}

static void TestTransmittanceEnergyConservation() {
    // 1. Zero-density identity: inscatter == 0, transmittance == 1.0.
    {
        std::array<float, 3> acc{0.0f, 0.0f, 0.0f};
        float T = 1.0f;
        for (u32 iz = 0u; iz < kVolFogSlicesZ; ++iz) {
            IntegrateVolFogStep({0.0f, 0.0f, 0.0f}, 0.0f, 1.5f, acc, T);
        }
        assert(acc[0] == 0.0f && acc[1] == 0.0f && acc[2] == 0.0f);
        assert(T == 1.0f);
    }

    // 2. Step-subdivision invariance (exact analytic energy conservation):
    // Integrating a uniform medium over 20 m in 1 step vs 16 steps vs 128 steps MUST agree!
    const std::array<float, 3> scatter{0.015f, 0.010f, 0.006f};
    const float sigma_t = 0.04f;
    const float total_dist = 20.0f;

    auto integrate_n = [&](int steps) {
        std::array<float, 3> acc{0.0f, 0.0f, 0.0f};
        float T = 1.0f;
        const float ds = total_dist / static_cast<float>(steps);
        for (int i = 0; i < steps; ++i) {
            const float prev_T = T;
            IntegrateVolFogStep(scatter, sigma_t, ds, acc, T);
            assert(T > 0.0f && T <= prev_T && T <= 1.0f);
        }
        return std::pair<std::array<float, 3>, float>{acc, T};
    };

    const auto [acc1, T1] = integrate_n(1);
    const auto [acc16, T16] = integrate_n(16);
    const auto [acc128, T128] = integrate_n(128);

    const float expected_T = std::exp(-sigma_t * total_dist);
    assert(std::fabs(T1 - expected_T) < 1e-5f);
    assert(std::fabs(T16 - expected_T) < 1e-5f);
    assert(std::fabs(T128 - expected_T) < 1e-5f);
    for (int c = 0; c < 3; ++c) {
        const float expected_S = (scatter[c] / sigma_t) * (1.0f - expected_T);
        assert(std::fabs(acc1[c] - expected_S) < 1e-5f);
        assert(std::fabs(acc16[c] - expected_S) < 1e-5f);
        assert(std::fabs(acc128[c] - expected_S) < 1e-5f);
    }

    std::printf("[volumetric-fog-test] Transmittance energy conservation & zero-density identity PASS\n");
}

static void ValidateOneSpv(const std::string& validator, const char* name, const u32* words,
                           size_t bytes) {
    const std::filesystem::path tmp_spv =
        std::filesystem::temp_directory_path() / (std::string{"bb_vf_test_"} + name + ".spv");
    {
        std::ofstream ofs(tmp_spv, std::ios::binary);
        assert(ofs.good());
        ofs.write(reinterpret_cast<const char*>(words), static_cast<std::streamsize>(bytes));
        assert(ofs.good());
    }
    const std::string cmd = validator + " --target-env vulkan1.3 \"" + tmp_spv.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    std::filesystem::remove(tmp_spv, ec);
    assert(rc == 0);
}

static void TestSpirvValidationAndProxyGuard() {
    std::string validator;
    const std::array<const char*, 3> candidates = {
        "/mnt/SSD2/Bloodborne_Vulkan_Project/AI_WORK_FOR_PORTING/toolchain/bin/spirv-val",
        "/usr/bin/spirv-val",
        "/usr/local/bin/spirv-val",
    };
    for (const char* p : candidates) {
        if (std::filesystem::exists(p)) {
            validator = p;
            break;
        }
    }
    if (validator.empty()) {
        if (std::system("command -v spirv-val >/dev/null 2>&1") == 0) {
            validator = "spirv-val";
        }
    }
    if (!validator.empty()) {
        ValidateOneSpv(validator, "volumetric_fog_resolve_comp", VOLUMETRIC_FOG_RESOLVE_COMP,
                       sizeof(VOLUMETRIC_FOG_RESOLVE_COMP));
        ValidateOneSpv(validator, "volumetric_fog_inject_comp", VOLUMETRIC_FOG_INJECT_COMP,
                       sizeof(VOLUMETRIC_FOG_INJECT_COMP));
        ValidateOneSpv(validator, "volumetric_fog_integrate_comp", VOLUMETRIC_FOG_INTEGRATE_COMP,
                       sizeof(VOLUMETRIC_FOG_INTEGRATE_COMP));
        ValidateOneSpv(validator, "volumetric_fog_apply_frag", VOLUMETRIC_FOG_APPLY_FRAG,
                       sizeof(VOLUMETRIC_FOG_APPLY_FRAG));
    } else {
        std::printf("[volumetric-fog-test] Note: spirv-val not found; skipping external validator\n");
    }

    // Strict DLSS/FSR/XeSS proxy-resolution safety guard on BOTH screen-sampling passes
    // (`volumetric_fog_apply.frag` AND `volumetric_fog_resolve.comp`):
    // MUST sample depth/G0/3D fog via normalized UV (`OpImageSampleExplicitLod` = 88)
    // and NEVER via raw integer `OpImageFetch` (`texelFetch`, opcode 95).
    auto check_proxy_safe = [](const u32* words, size_t nwords) {
        assert(nwords >= 5u && words[0] == 0x07230203u);
        u32 op_image_fetch = 0u;
        u32 op_sample_explicit_lod = 0u;
        for (size_t i = 5u; i < nwords;) {
            const u32 wc = words[i] >> 16u;
            const u32 op = words[i] & 0xFFFFu;
            assert(wc >= 1u && i + wc <= nwords);
            if (op == 95u) {
                ++op_image_fetch;
            } else if (op == 88u) {
                ++op_sample_explicit_lod;
            }
            i += wc;
        }
        assert(op_image_fetch == 0u);
        assert(op_sample_explicit_lod >= 2u);
    };
    check_proxy_safe(VOLUMETRIC_FOG_APPLY_FRAG, sizeof(VOLUMETRIC_FOG_APPLY_FRAG) / sizeof(u32));
    check_proxy_safe(VOLUMETRIC_FOG_RESOLVE_COMP, sizeof(VOLUMETRIC_FOG_RESOLVE_COMP) / sizeof(u32));

    std::printf(
        "[volumetric-fog-test] spirv-val --target-env vulkan1.3 (resolve + inject + integrate + apply + 0 OpImageFetch proxy guard) PASS\n");
}

static VolFogUbo MakeTestUbo(int mode, float sigma_override = -1.0f) {
    const VolumetricFogDepthParams dp = ComputeVolFogDepthParams(0.25f, 120.0f);
    const VolFogArtTuning art = ComputeVolFogArtTuning(mode, 1.0f);

    VolFogUbo ubo{};
    // Identity inv_view (camera at origin looking along +Z):
    ubo.inv_view[0] = 1.0f;
    ubo.inv_view[5] = 1.0f;
    ubo.inv_view[10] = 1.0f;
    // Standard 16:9 perspective projection (`+Y` down in NDC):
    ubo.cur_proj[0] = 1.428148f;
    ubo.cur_proj[1] = -2.538930f;
    ubo.cur_proj[2] = 1.0000333f;
    ubo.cur_proj[3] = -0.1f;
    ubo.grid_depth[0] = dp.near_z;
    ubo.grid_depth[1] = dp.far_z;
    ubo.grid_depth[2] = dp.log_ratio;
    ubo.grid_depth[3] = dp.inv_log_ratio;
    ubo.cluster_depth[0] = 0.1f;
    ubo.cluster_depth[1] = 1.0f / 7.8477625f;
    ubo.cluster_depth[2] = 16.0f;
    ubo.cluster_depth[3] = 9.0f;
    ubo.art_params[0] = (sigma_override >= 0.0f) ? sigma_override : art.sigma_base;
    ubo.art_params[1] = art.dir_gain;
    ubo.art_params[2] = art.local_gain;
    ubo.art_params[3] = art.mie_g;
    ubo.art_params2[0] = art.ambient_gain;
    ubo.art_params2[1] = art.height_strength;
    ubo.art_params2[2] = art.temporal_blend;
    ubo.art_params2[3] = 0.0f;
    ubo.cluster_ctrl[2] = kClusterSlicesZ;
    ubo.flags[0] = kVolFogFlagDisableJitter;
    ubo.flags[1] = static_cast<u32>(mode);
    return ubo;
}

static void TestVulkanComputeVolumetricFog() {
    Vulkan::Instance instance(0, false);
    Vulkan::Scheduler scheduler(instance);
    Vulkan::Runtime runtime(instance, scheduler);
    Vulkan::VkVolumetricFog volfog(instance, scheduler, runtime, nullptr);

    // 1. Lazy allocation contract: 0 B VRAM allocated until first activation.
    assert(!volfog.HasAllocatedTargets());

    // 2. Zero-density identity on GPU (`sigma_base == 0.0`):
    // Every integrated slice MUST equal `(0, 0, 0, 1.0)`.
    std::vector<std::array<float, 4>> col_zero;
    {
        const VolFogUbo ubo_zero = MakeTestUbo(1, 0.0f);
        assert(volfog.RunComputeValidationReadback(ubo_zero, col_zero));
        assert(volfog.HasAllocatedTargets());
        assert(col_zero.size() == kVolFogSlicesZ);
        for (u32 z = 0u; z < kVolFogSlicesZ; ++z) {
            assert(std::fabs(col_zero[z][0]) < 1e-4f);
            assert(std::fabs(col_zero[z][1]) < 1e-4f);
            assert(std::fabs(col_zero[z][2]) < 1e-4f);
            assert(std::fabs(col_zero[z][3] - 1.0f) < 1e-3f);
        }
    }

    // 3. Subtle vs Atmospheric live GPU compute dispatch & energy conservation:
    std::vector<std::array<float, 4>> col_subtle;
    std::vector<std::array<float, 4>> col_atmos;
    {
        const VolFogUbo ubo_subtle = MakeTestUbo(1);
        assert(volfog.RunComputeValidationReadback(ubo_subtle, col_subtle));
        assert(col_subtle.size() == kVolFogSlicesZ);

        const VolFogUbo ubo_atmos = MakeTestUbo(2);
        assert(volfog.RunComputeValidationReadback(ubo_atmos, col_atmos));
        assert(col_atmos.size() == kVolFogSlicesZ);

        float prev_ts = 1.0f;
        float prev_ta = 1.0f;
        for (u32 z = 0u; z < kVolFogSlicesZ; ++z) {
            const float ts = col_subtle[z][3];
            const float ta = col_atmos[z][3];
            assert(std::isfinite(ts) && ts > 0.0f && ts <= 1.0f);
            assert(std::isfinite(ta) && ta > 0.0f && ta <= 1.0f);
            assert(ts <= prev_ts + 1e-3f);
            assert(ta <= prev_ta + 1e-3f);
            prev_ts = ts;
            prev_ta = ta;
            for (int c = 0; c < 3; ++c) {
                assert(std::isfinite(col_subtle[z][c]) && col_subtle[z][c] >= 0.0f);
                assert(std::isfinite(col_atmos[z][c]) && col_atmos[z][c] >= 0.0f);
            }
        }
        // Far slice must exhibit real extinction (T < 1.0) and positive inscatter, while staying
        // restrained (never opaque wildfire soup: T > 0.55 even at 120m!).
        assert(col_subtle.back()[3] < 0.99f && col_subtle.back()[3] > 0.70f);
        assert(col_atmos.back()[3] < col_subtle.back()[3] && col_atmos.back()[3] > 0.55f);
        assert(col_subtle.back()[2] > 0.0f && col_atmos.back()[2] > col_subtle.back()[2]);
    }

    // 4. Switching back to Off releases all 3D froxel VRAM targets cleanly.
    BbSettings::SetVolumetricFogMode(0);
    volfog.ReleaseDisabledTargets();
    assert(!volfog.HasAllocatedTargets());

    std::printf(
        "[volumetric-fog-test] Live Vulkan compute dispatch (lazy alloc, zero-density identity, Subtle/Atmospheric energy conservation, VRAM release) PASS\n");
}

int main() {
    TestGridProfileAbiAndArtTuning();
    TestLogarithmicSlicesAndPhase();
    TestTransmittanceEnergyConservation();
    TestSpirvValidationAndProxyGuard();
    TestVulkanComputeVolumetricFog();
    std::printf("[volumetric-fog-test] ALL PASS\n");
    return 0;
}

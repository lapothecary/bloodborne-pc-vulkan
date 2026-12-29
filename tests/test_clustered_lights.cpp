// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8) Step 2.2 unit & Vulkan compute tests for GPU Clustered Light Culling & Shading:
//   1. BB_GPU_CLUSTERED_LIGHTS env parser (default Active = 1 on beta, explicit 0 = Off, 2 = Audit)
//   2. Compact VRAM profile (`<= 6.5 GiB` tight VRAM vs full pool) & std430 ABI `static_assert`
//      (GpuClusteredLight = 96 B, GpuClusteredSpotProj = 64 B, GpuClusterShadePushConstants = 48 B)
//   3. Logarithmic Z-slicing monotonicity, conservative far slice, and inverse round-trip
//   4. View-space AABB-vs-Sphere, Spot-Cone, `ExtractSpotConeFromProjRows`, AND `SpotLegacy` wide-cone
//      far-rim test (`45 deg`, `d = 1.25 * r`, `pw = 0.9 * r` -> 0 false negatives)
//   5. `IsClusteredLightsShadeEffective()` live A/B toggle & zero-flicker in-flight gating
//   6. `ClassifyLegacyLightAccPsHash` mapping across all `GXLightAcc_*` shader categories
//   7. `spirv-val --target-env vulkan1.3` validation of ALL 3 shaders:
//        `CLUSTER_LIGHT_CULL_COMP`, `CLUSTERED_LIGHTS_SHADE_VERT`, `CLUSTERED_LIGHTS_SHADE_FRAG`
//   8. Live Vulkan compute execution of `CLUSTER_LIGHT_CULL_COMP` with `MemoryType::Stream` lights,
//      `DeviceLocal` `stats_dev_buf` + `copyBuffer` to `HostCached` readback, 64-light cooperative
//      LDS batching, and workgroup prefix-sum/reductions:
//        - Exact 3,456-cluster CPU-vs-GPU parity (Point, SpotPhysical, SpotLegacy far-rim, Muted,
//          Off-frustum, Distant > 256 m)
//        - Strict `max_indices` overflow guard + canary zone verifying 0 OOB writes
//        - Packed 2x u16 `max_per_cluster = 128` capacity (>64..128 lights, 0 overflow, exact unpack)
//        - Strict `max_per_cluster = 128` cap guard (`144` lights) & `kClusterCullFlagSkipShadowed`

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "bbgpu/shaders/cluster_light_cull_comp.h"
#include "bbgpu/shaders/clustered_lights_shade_frag.h"
#include "bbgpu/shaders/clustered_lights_shade_vert.h"
#include "buffers/buffer.h"
#include "render/clustered_light_types.h"
#include "render/scheduler.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_fire_heat_haze.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

using namespace Vulkan;

static void TestEnvVramAndAbi() {
    // Default Active = 1 on beta (explicit 0 = Off -> 0 B VRAM, 0.000 ms CPU/GPU).
    assert(ParseClusteredLightsModeEnv(nullptr) == ClusteredLightsMode::Active);
    assert(ParseClusteredLightsModeEnv("") == ClusteredLightsMode::Active);
    assert(ParseClusteredLightsModeEnv("abc") == ClusteredLightsMode::Active);
    assert(ParseClusteredLightsModeEnv("0") == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("-1") == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("1") == ClusteredLightsMode::Active);
    assert(ParseClusteredLightsModeEnv("2") == ClusteredLightsMode::Audit);
    assert(ParseClusteredLightsModeEnv("7") == ClusteredLightsMode::Active);

    // Compact vs full VRAM profiles (fixed-stride packed 2x u16 indices + SpotProj + stats).
    const auto full = ComputeClusteredLightPoolProfile(false);
    const auto compact = ComputeClusteredLightPoolProfile(true);
    assert(!full.tight_vram && full.max_lights == 1024u && full.max_spots == 128u &&
           full.max_lights_per_cluster == 128u &&
           full.max_cluster_indices == kTotalClusters * 64u);
    assert(compact.tight_vram && compact.max_lights == 512u && compact.max_spots == 128u &&
           compact.max_lights_per_cluster == 128u &&
           compact.max_cluster_indices == kTotalClusters * 64u);
    assert(full.ring_slots == 4u && compact.ring_slots == 4u);
    assert(full.total_ring_bytes < 5u * 1024u * 1024u);
    assert(compact.total_ring_bytes < 5u * 1024u * 1024u);
    assert(compact.total_ring_bytes < full.total_ring_bytes);

    // Sealed ABI checks.
    static_assert(sizeof(GpuClusteredLight) == 96u);
    static_assert(alignof(GpuClusteredLight) == 16u);
    static_assert(sizeof(GpuClusteredSpotProj) == 64u);
    static_assert(alignof(GpuClusteredSpotProj) == 16u);
    static_assert(sizeof(GpuClusterGridEntry) == 8u);
    static_assert(sizeof(GpuClusterCullStats) == 128u);
    static_assert(sizeof(GpuClusterCullPushConstants) == 64u);
    static_assert(sizeof(GpuClusterShadePushConstants) == 48u);
    static_assert(kTotalClusters == 3456u);
    static_assert(kClusterMaxLightsPerCluster == 128u);

    // Meta0 packing/unpacking round-trip with spot_proj_idx [16..23] and shadow_slot [24..31].
    const u32 m_pt = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);
    assert((m_pt & kClusterLightTypeMask) == 0u);
    assert(((m_pt >> 8u) & 0xFFu) == 0x65u);
    assert(UnpackClusterLightSpotProjIdx(m_pt) == kClusterNoSpotProj);

    const u32 m_sp =
        PackClusterLightMeta0(ClusteredLightType::SpotLegacy, true, false, 0x6du, 42u, 3u);
    assert((m_sp & kClusterLightTypeMask) == static_cast<u32>(ClusteredLightType::SpotLegacy));
    assert((m_sp & kClusterLightFlagShadowed) != 0u);
    assert(((m_sp >> 8u) & 0xFFu) == 0x6du);
    assert(UnpackClusterLightSpotProjIdx(m_sp) == 42u);
    assert(((m_sp >> 24u) & 0xFFu) == 3u);

    // Legacy PS hash classification checks.
    assert(ClassifyLegacyLightAccPsHash(0xd92266b9ULL) == LegacyLightAccCategory::DirOrIbl);
    assert(ClassifyLegacyLightAccPsHash(0x3fe9e964ULL) == LegacyLightAccCategory::DirOrIbl);
    assert(ClassifyLegacyLightAccPsHash(0x7cc2c044ULL) == LegacyLightAccCategory::UnshadowedPoint);
    assert(ClassifyLegacyLightAccPsHash(0x370174f7ULL) == LegacyLightAccCategory::UnshadowedPoint);
    assert(ClassifyLegacyLightAccPsHash(0x9f9ef267ULL) == LegacyLightAccCategory::UnshadowedPoint);
    assert(ClassifyLegacyLightAccPsHash(0xe96447c3ULL) == LegacyLightAccCategory::ShadowedPoint);
    assert(ClassifyLegacyLightAccPsHash(0xf40da260ULL) == LegacyLightAccCategory::ShadowedPoint);
    assert(ClassifyLegacyLightAccPsHash(0x0ef50047ULL) == LegacyLightAccCategory::ShadowedPoint);
    assert(ClassifyLegacyLightAccPsHash(0xbae5454eULL) == LegacyLightAccCategory::UnshadowedSpot);
    assert(ClassifyLegacyLightAccPsHash(0x82951fa5ULL) == LegacyLightAccCategory::ShadowedSpot);
    assert(ClassifyLegacyLightAccPsHash(0x02aee188ULL) == LegacyLightAccCategory::Line);
    assert(ClassifyLegacyLightAccPsHash(0x12345678ULL) == LegacyLightAccCategory::Other);

    // SSAO source PS classification (AO=Default half-res [r13+0x68] vs full-res [r13+0xc0]).
    assert(ClassifyClusteredSsaoSourcePs(0xc45c51cbULL) == ClusteredSsaoSourceKind::FullRes);
    assert(ClassifyClusteredSsaoSourcePs(0x114b2257ULL) == ClusteredSsaoSourceKind::FullRes);
    assert(ClassifyClusteredSsaoSourcePs(0x7efecca6ULL) == ClusteredSsaoSourceKind::FullRes);
    assert(ClassifyClusteredSsaoSourcePs(0xb5f8c858ULL) == ClusteredSsaoSourceKind::FullRes);
    assert(ClassifyClusteredSsaoSourcePs(0xcbbca5dcULL) == ClusteredSsaoSourceKind::HalfRes);
    assert(ClassifyClusteredSsaoSourcePs(0x83da8467ULL) == ClusteredSsaoSourceKind::HalfRes);
    assert(ClassifyClusteredSsaoSourcePs(0x7b1a6a02ULL) == ClusteredSsaoSourceKind::HalfRes);
    assert(ClassifyClusteredSsaoSourcePs(0x63bf8617ULL) == ClusteredSsaoSourceKind::HalfRes);
    assert(ClassifyClusteredSsaoSourcePs(0x5196090eULL) == ClusteredSsaoSourceKind::HalfRes);
    assert(ClassifyClusteredSsaoSourcePs(0xa707b215ULL) == ClusteredSsaoSourceKind::HalfRes);
    assert(ClassifyClusteredSsaoSourcePs(0x3fe9e964ULL) == ClusteredSsaoSourceKind::None);
    assert(ClassifyClusteredSsaoSourcePs(0xd92266b9ULL) == ClusteredSsaoSourceKind::None);
}

static void TestLiveShadeGating() {
    // Off & Audit must NEVER shade, regardless of flags.
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Off, false, true, true, false,
                                            false, false));
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Off, false, true, true, false,
                                            false, true));
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Audit, false, true, true, false,
                                            false, false));
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Audit, false, true, true, false,
                                            false, true));

    // Active healthy frame -> shades.
    assert(IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, false, true, true, false,
                                           false, false));
    assert(IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, false, true, true, false,
                                           false, true));

    // Not ready or missing fresh snapshot -> never shades (seamless legacy).
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, false, false, true, false,
                                            false, false));
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, false, true, false, false,
                                            false, true));

    // Live Force Legacy toggle / truncation / overflow fallback on non-compacted frames.
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, true, true, true, false,
                                            false, false));
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, false, true, true, true,
                                            false, false));
    assert(!IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, false, true, true, false,
                                            true, false));

    // Zero-flicker transition: if CPU 1 already compacted this in-flight frame before Force Legacy
    // toggled ON, finish shading this frame via clustered lighting so 0 lights vanish for 1 frame.
    assert(IsClusteredLightsShadeEffective(ClusteredLightsMode::Active, true, true, true, false,
                                           false, true));

    // Force Legacy zero-overhead cull skip: in Active mode (NOT Audit/Off), once CPU 1 stopped
    // compacting (!cpu1_compacted), ExecuteCull skips upload & vkCmdDispatch (0.000 ms GPU), while
    // the 1 transition frame (cpu1_compacted == true) still runs cull+shade for zero flicker.
    assert(!ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Off, true, false));
    assert(!ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Audit, true, false));
    assert(!ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Audit, true, true));
    assert(!ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Active, false, false));
    assert(!ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Active, false, true));
    assert(!ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Active, true, true));
    assert(ShouldSkipClusteredLightCullForForceLegacy(ClusteredLightsMode::Active, true, false));
}

static void TestLogarithmicZSlicing() {
    const auto dp = ComputeClusterDepthParams(0.1f, 3000.0f);
    assert(std::fabs(dp.z_near - 0.1f) < 1e-5f);
    assert(std::fabs(dp.z_cluster_far - 256.0f) < 1e-4f);
    assert(std::fabs(dp.cam_far - 3000.0f) < 1e-3f);

    float prev_z1 = dp.z_near;
    for (u32 tz = 0u; tz < kClusterSlicesZ; ++tz) {
        float z0 = 0.0f;
        float z1 = 0.0f;
        ComputeClusterSliceBounds(tz, kClusterSlicesZ, dp, z0, z1);
        assert(z0 > 0.0f && z1 > z0);
        if (tz > 0u) {
            assert(std::fabs(z0 - prev_z1) < 1e-4f);
        } else {
            assert(std::fabs(z0 - dp.z_near) < 1e-5f);
        }
        if (tz + 1u == kClusterSlicesZ) {
            assert(std::fabs(z1 - 3000.0f) < 1e-3f);
        }
        const float mid = (tz + 1u == kClusterSlicesZ)
                              ? std::sqrt(z0 * dp.z_cluster_far)
                              : std::sqrt(z0 * z1);
        assert(ComputeClusterSliceFromDepth(mid, kClusterSlicesZ, dp) == tz);
        prev_z1 = z1;
    }

    assert(ComputeClusterSliceFromDepth(0.01f, kClusterSlicesZ, dp) == 0u);
    assert(ComputeClusterSliceFromDepth(0.1f, kClusterSlicesZ, dp) == 0u);
    assert(ComputeClusterSliceFromDepth(500.0f, kClusterSlicesZ, dp) == kClusterSlicesZ - 1u);
    assert(ComputeClusterSliceFromDepth(2999.0f, kClusterSlicesZ, dp) == kClusterSlicesZ - 1u);
}

static void TestGeometryAndSpotExtraction() {
    const ClusterViewAabb box{{-1.0f, -1.0f, 5.0f}, {1.0f, 1.0f, 10.0f}};

    // Sphere vs AABB edge cases.
    assert(TestSphereVsClusterAabb({0.0f, 0.0f, 7.5f}, 0.5f, box));
    assert(TestSphereVsClusterAabb({2.0f, 0.0f, 7.5f}, 1.01f, box));
    assert(!TestSphereVsClusterAabb({2.5f, 0.0f, 7.5f}, 1.0f, box));
    assert(!TestSphereVsClusterAabb({0.0f, 0.0f, -5.0f}, 2.0f, box));
    assert(!TestSphereVsClusterAabb({0.0f, 0.0f, 7.5f}, 0.0f, box));

    // Spot cone vs AABB edge cases.
    const float cos30 = std::cos(30.0f * 3.14159265f / 180.0f);
    assert(TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, 1.0f}, 12.0f, cos30, box));
    assert(!TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, -1.0f}, 12.0f, cos30, box));
    const ClusterViewAabb far_z_box{{-0.5f, -0.5f, 20.0f}, {0.5f, 0.5f, 22.0f}};
    assert(!TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {1.0f, 0.0f, 0.0f}, 30.0f, cos30, far_z_box));
    assert(!TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, 1.0f}, 1.0f, cos30, far_z_box));
    assert(TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, -1.0f}, 1.0f, -1.0f, far_z_box));

    // CRITICAL SpotLegacy wide-cone far-rim test (45 deg half-angle, r = 10.0, pw = 0.9 * r = 9.0,
    // radial distance d = 1.25 * r = 12.5 inside the cone):
    //   x = sqrt((1.25*r)^2 - (0.9*r)^2) = 8.674676 (< pw = 9.0 -> strictly inside 45 deg cone!).
    const float r = 10.0f;
    const float cos45 = std::cos(45.0f * 3.14159265f / 180.0f);
    const std::array<float, 3> apex = {0.0f, 0.0f, 10.0f};
    const std::array<float, 3> sdir = {0.0f, 0.0f, 1.0f};
    const float rim_x = std::sqrt((1.25f * r) * (1.25f * r) - (0.9f * r) * (0.9f * r)); // ~8.675
    const float rim_z = apex[2] + 0.9f * r;                                             // 19.0
    const ClusterViewAabb rim_box{{rim_x - 0.05f, -0.05f, rim_z - 0.05f},
                                  {rim_x + 0.05f, 0.05f, rim_z + 0.05f}};
    // Raw sphere radius `r` WOULD falsely cull the far-rim point (since d = 1.25*r > r)!
    assert(!TestSphereVsClusterAabb(apex, r, rim_box));
    // Expanded SpotLegacy cull radius `r / max(cos_outer, 0.25)` MUST accept it!
    const float cull_r_leg =
        ComputeClusterLightCullRadius(ClusteredLightType::SpotLegacy, r, cos45);
    assert(cull_r_leg > 1.41f * r);
    assert(TestSphereVsClusterAabb(apex, cull_r_leg, rim_box));
    assert(TestSpotConeVsClusterAabb(apex, sdir, r, cos45, rim_box));
    // Meanwhile, a point beyond axial `range = r` (pw = 1.15 * r) MUST still be culled axially!
    const ClusterViewAabb past_axial_box{{-0.05f, -0.05f, apex[2] + 1.15f * r},
                                         {0.05f, 0.05f, apex[2] + 1.25f * r}};
    assert(!TestSpotConeVsClusterAabb(apex, sdir, r, cos45, past_axial_box));
    // SpotPhysical uses exact radial distance `r` (not expanded).
    assert(std::fabs(ComputeClusterLightCullRadius(ClusteredLightType::SpotPhysical, r, cos45) -
                     r) < 1e-5f);

    // Spot matrix row extraction (90 deg full cone -> 45 deg half-angle -> tan=1, cos=1/sqrt(2)).
    const float r0[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const float r1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
    const float r3[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    float dir_cos[4]{};
    ExtractSpotConeFromProjRows(r0, r1, r3, dir_cos);
    assert(std::fabs(dir_cos[0]) < 1e-5f);
    assert(std::fabs(dir_cos[1]) < 1e-5f);
    assert(std::fabs(dir_cos[2] - 1.0f) < 1e-5f);
    assert(std::fabs(dir_cos[3] - 0.70710678f) < 1e-4f);

    const float rz[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ExtractSpotConeFromProjRows(rz, rz, rz, dir_cos);
    assert(dir_cos[3] == -1.0f);
}

static void ValidateOneSpv(const std::string& validator, const char* name, const u32* words,
                           size_t bytes) {
    const std::filesystem::path tmp_spv =
        std::filesystem::temp_directory_path() / (std::string{"bb_test_"} + name + ".spv");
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

static void TestSpirvValidation() {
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
    if (validator.empty()) {
        std::printf("[clustered-lights-test] Note: spirv-val not found; skipping SPIR-V check\n");
        return;
    }

    ValidateOneSpv(validator, "cluster_light_cull_comp", CLUSTER_LIGHT_CULL_COMP,
                   sizeof(CLUSTER_LIGHT_CULL_COMP));
    ValidateOneSpv(validator, "clustered_lights_shade_vert", CLUSTERED_LIGHTS_SHADE_VERT,
                   sizeof(CLUSTERED_LIGHTS_SHADE_VERT));
    ValidateOneSpv(validator, "clustered_lights_shade_frag", CLUSTERED_LIGHTS_SHADE_FRAG,
                   sizeof(CLUSTERED_LIGHTS_SHADE_FRAG));

    // DLSS/FSR/XeSS proxy resolution safety guard: `clustered_lights_shade.frag` MUST sample
    // all G-Buffer + AO textures via normalized UV (`OpImageSampleExplicitLod` = 88) and NEVER
    // via raw integer `OpImageFetch` (`texelFetch`, opcode 95), because `LightAcc` can run at
    // reduced proxy size while G-Buffer attachments are native full-res (e.g. `AO=Default`).
    {
        const u32* words = CLUSTERED_LIGHTS_SHADE_FRAG;
        const size_t nwords = sizeof(CLUSTERED_LIGHTS_SHADE_FRAG) / sizeof(u32);
        assert(nwords >= 5u && words[0] == 0x07230203u);
        u32 op_image_fetch = 0u;
        u32 op_sample_explicit_lod = 0u;
        for (size_t i = 5u; i < nwords;) {
            const u32 wc = words[i] >> 16u;
            const u32 op = words[i] & 0xFFFFu;
            assert(wc >= 1u && i + wc <= nwords);
            if (op == 95u) { // SpvOpImageFetch
                ++op_image_fetch;
            } else if (op == 88u) { // SpvOpImageSampleExplicitLod
                ++op_sample_explicit_lod;
            }
            i += wc;
        }
        assert(op_image_fetch == 0u);
        assert(op_sample_explicit_lod >= 5u);
    }

    std::printf(
        "[clustered-lights-test] spirv-val --target-env vulkan1.3 (cull + shade.vert + shade.frag + 0 OpImageFetch proxy guard) PASS\n");
}

static void TestVulkanComputeClusterCull() {
    Vulkan::Instance instance(0, false);
    static vk::detail::DynamicLoader loader;
    vk::detail::DispatchLoaderDynamic d;
    d.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
    d.init(instance.GetInstance());
    d.init(instance.GetDevice());
    Vulkan::Scheduler scheduler(instance);
    const vk::Device dev = instance.GetDevice();

    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    auto dsl = Check(dev.createDescriptorSetLayoutUnique(
        {
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        },
        nullptr, d));
    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(GpuClusterCullPushConstants),
    };
    const vk::DescriptorSetLayout dsl_h = *dsl;
    auto pipe_layout = Check(dev.createPipelineLayoutUnique(
        {
            .setLayoutCount = 1u,
            .pSetLayouts = &dsl_h,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pc_range,
        },
        nullptr, d));
    auto mod = Check(dev.createShaderModuleUnique(
        {
            .codeSize = sizeof(CLUSTER_LIGHT_CULL_COMP),
            .pCode = CLUSTER_LIGHT_CULL_COMP,
        },
        nullptr, d));
    auto pipeline = Check(dev.createComputePipelineUnique(
        {},
        vk::ComputePipelineCreateInfo{
            .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = *mod, .pName = "main"},
            .layout = *pipe_layout,
        },
        nullptr, d));

    // Mirror production Step 2.2 + B4-1 fixed-stride packed u16 memory types.
    static constexpr u32 kMaxLights = 256u;
    static constexpr u32 kIndicesBufWords = kTotalClusters * (kClusterMaxLightsPerCluster / 2u);
    VideoCore::Buffer lights_buf(instance, 0, kMaxLights * sizeof(GpuClusteredLight),
                                 VideoCore::MemoryType::Stream, "TestLightsStream");
    VideoCore::Buffer grid_buf(instance, 0, kTotalClusters * sizeof(GpuClusterGridEntry),
                               VideoCore::MemoryType::HostCached, "TestGrid");
    VideoCore::Buffer indices_buf(instance, 0, kIndicesBufWords * sizeof(u32),
                                  VideoCore::MemoryType::HostCached, "TestIndices");
    VideoCore::Buffer stats_dev_buf(instance, 0, sizeof(GpuClusterCullStats),
                                    VideoCore::MemoryType::DeviceLocal, "TestStatsDev");
    VideoCore::Buffer stats_rb_buf(instance, 0, sizeof(GpuClusterCullStats),
                                   VideoCore::MemoryType::HostCached, "TestStatsRb");

    const auto dp = ComputeClusterDepthParams(0.1f, 3000.0f);
    const float inv_proj_x = 1.0f / 1.0f;
    const float inv_proj_y = 1.0f / 1.7777778f;

    auto dispatch = [&](const std::vector<GpuClusteredLight>& lights, u32 max_per_cluster,
                        u32 max_index_words,
                        u32 fill_canary_from = kTotalClusters * (kClusterMaxLightsPerCluster / 2u),
                        u32 extra_flags = kClusterCullFlagWriteStats) {
        assert(lights.size() <= kMaxLights);
        if (!lights.empty()) {
            std::memcpy(lights_buf.mapped_data.data(), lights.data(),
                        lights.size() * sizeof(GpuClusteredLight));
            lights_buf.Flush(0u, lights.size() * sizeof(GpuClusteredLight));
        }
        if (fill_canary_from < kIndicesBufWords) {
            auto* idx_ptr = reinterpret_cast<u32*>(indices_buf.mapped_data.data());
            for (u32 i = fill_canary_from; i < kIndicesBufWords; ++i) {
                idx_ptr[i] = 0xDEADBEEFu;
            }
            indices_buf.Flush(0u, kIndicesBufWords * sizeof(u32));
        }

        GpuClusterCullPushConstants pc{};
        pc.tiles_x = kClusterTilesX;
        pc.tiles_y = kClusterTilesY;
        pc.slices_z = kClusterSlicesZ;
        pc.light_count = static_cast<u32>(lights.size());
        pc.max_per_cluster = max_per_cluster;
        pc.max_indices = max_index_words;
        pc.flags = kClusterCullFlagYTopPosNdc | extra_flags;
        pc.z_near = dp.z_near;
        pc.z_cluster_far = dp.z_cluster_far;
        pc.cam_far = dp.cam_far;
        pc.inv_proj_x = inv_proj_x;
        pc.inv_proj_y = inv_proj_y;
        pc.log_far_over_near = dp.log_far_over_near;

        const vk::Buffer lh = lights_buf.Handle();
        const vk::Buffer gh = grid_buf.Handle();
        const vk::Buffer ih = indices_buf.Handle();
        const vk::Buffer sdh = stats_dev_buf.Handle();
        const vk::Buffer srh = stats_rb_buf.Handle();
        const vk::Pipeline ph = *pipeline;
        const vk::PipelineLayout plh = *pipe_layout;

        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            cmdbuf.fillBuffer(sdh, 0u, sizeof(GpuClusterCullStats), 0u, d);
            const vk::MemoryBarrier2 pre{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderStorageWrite,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &pre}, d);

            const std::array<vk::DescriptorBufferInfo, 4> infos{{
                {lh, 0u, VK_WHOLE_SIZE},
                {gh, 0u, VK_WHOLE_SIZE},
                {ih, 0u, VK_WHOLE_SIZE},
                {sdh, 0u, sizeof(GpuClusterCullStats)},
            }};
            std::array<vk::WriteDescriptorSet, 4> writes{};
            for (u32 b = 0u; b < 4u; ++b) {
                writes[b] = {
                    .dstBinding = b,
                    .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &infos[b],
                };
            }
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ph, d);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, plh, 0u, writes, d);
            cmdbuf.pushConstants(plh, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc, d);
            cmdbuf.dispatch(kTotalClusters / kClusterCullWorkgroupSize, 1u, 1u, d);

            const vk::MemoryBarrier2 post_cull{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer |
                                vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead |
                                 vk::AccessFlagBits2::eHostRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_cull}, d);

            const vk::BufferCopy copy_region{0u, 0u, sizeof(GpuClusterCullStats)};
            cmdbuf.copyBuffer(sdh, srh, 1u, &copy_region, d);

            const vk::MemoryBarrier2 post_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_copy}, d);
        });
        scheduler.Finish();
        grid_buf.Invalidate(0u, kTotalClusters * sizeof(GpuClusterGridEntry));
        indices_buf.Invalidate(0u, kIndicesBufWords * sizeof(u32));
        stats_rb_buf.Invalidate(0u, sizeof(GpuClusterCullStats));
    };
    auto unpack_idx = [](const u32* words, u32 base_word, u32 k) noexcept -> u32 {
        return (words[base_word + (k >> 1u)] >> ((k & 1u) * 16u)) & 0xFFFFu;
    };

    // Case A: Exact 3,456-cluster CPU vs GPU parity across Point, Muted, Off-frustum, SpotPhysical,
    // Distant bonfire (>256 m), and wide-cone SpotLegacy (verifying far-rim `r / cos_outer` expansion).
    std::vector<GpuClusteredLight> case_a(6);
    case_a[0].pos_view_radius[0] = 0.0f;
    case_a[0].pos_view_radius[1] = 0.0f;
    case_a[0].pos_view_radius[2] = 10.0f;
    case_a[0].pos_view_radius[3] = 2.0f;
    case_a[0].spot_dir_cos[2] = 1.0f;
    case_a[0].spot_dir_cos[3] = -1.0f;
    case_a[0].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);

    case_a[1].pos_view_radius[2] = 10.0f;
    case_a[1].pos_view_radius[3] = 500.0f;
    case_a[1].spot_dir_cos[2] = 1.0f;
    case_a[1].spot_dir_cos[3] = -1.0f;
    case_a[1].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, false, true, 0x6au);

    case_a[2].pos_view_radius[2] = -20.0f;
    case_a[2].pos_view_radius[3] = 5.0f;
    case_a[2].spot_dir_cos[2] = 1.0f;
    case_a[2].spot_dir_cos[3] = -1.0f;
    case_a[2].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);

    case_a[3].pos_view_radius[0] = 0.0f;
    case_a[3].pos_view_radius[1] = 0.0f;
    case_a[3].pos_view_radius[2] = 4.0f;
    case_a[3].pos_view_radius[3] = 12.0f;
    case_a[3].spot_dir_cos[0] = 1.0f;
    case_a[3].spot_dir_cos[1] = 0.0f;
    case_a[3].spot_dir_cos[2] = 0.0f;
    case_a[3].spot_dir_cos[3] = std::cos(30.0f * 3.14159265f / 180.0f);
    case_a[3].meta[0] = PackClusterLightMeta0(ClusteredLightType::SpotPhysical, false, false, 0x67u, 0u);

    case_a[4].pos_view_radius[0] = 0.0f;
    case_a[4].pos_view_radius[1] = 0.0f;
    case_a[4].pos_view_radius[2] = 500.0f;
    case_a[4].pos_view_radius[3] = 25.0f;
    case_a[4].spot_dir_cos[2] = 1.0f;
    case_a[4].spot_dir_cos[3] = -1.0f;
    case_a[4].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, true, false, 0x6bu);

    // Light 5: 45-deg SpotLegacy pointing +Z from (0, 0, 10), r = 10 -> far-rim hits cluster at
    // (rim_x = 8.675, 0, 19.0) where radial distance d = 12.5 = 1.25 * r > r!
    case_a[5].pos_view_radius[0] = 0.0f;
    case_a[5].pos_view_radius[1] = 0.0f;
    case_a[5].pos_view_radius[2] = 10.0f;
    case_a[5].pos_view_radius[3] = 10.0f;
    case_a[5].spot_dir_cos[0] = 0.0f;
    case_a[5].spot_dir_cos[1] = 0.0f;
    case_a[5].spot_dir_cos[2] = 1.0f;
    case_a[5].spot_dir_cos[3] = std::cos(45.0f * 3.14159265f / 180.0f);
    case_a[5].meta[0] = PackClusterLightMeta0(ClusteredLightType::SpotLegacy, false, false, 0x6cu, 1u);

    dispatch(case_a, kClusterMaxLightsPerCluster, kIndicesBufWords);

    GpuClusterCullStats st{};
    std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
    const auto* grid = reinterpret_cast<const GpuClusterGridEntry*>(grid_buf.mapped_data.data());
    const auto* indices = reinterpret_cast<const u32*>(indices_buf.mapped_data.data());

    assert(st.overflow_count == 0u);
    assert(st.per_cluster_clamped == 0u);
    assert(st.non_empty_clusters > 0u);
    assert(st.slice_non_empty[kClusterSlicesZ - 1u] > 0u);

    // Find exact cluster enclosing the SpotLegacy far-rim point (8.675, 0.0, 19.0).
    const float rim_x = std::sqrt((12.5f * 12.5f) - (9.0f * 9.0f));
    const float rim_z = 19.0f;
    const float rim_u = 0.5f * ((rim_x / (rim_z * inv_proj_x)) + 1.0f);
    const u32 rim_tx = std::min<u32>(static_cast<u32>(rim_u * float(kClusterTilesX)), kClusterTilesX - 1u);
    const u32 rim_ty = kClusterTilesY / 2u;
    const u32 rim_tz = ComputeClusterSliceFromDepth(rim_z, kClusterSlicesZ, dp);
    const u32 rim_cidx = (rim_tz * kClusterTilesY + rim_ty) * kClusterTilesX + rim_tx;
    bool found_spot_legacy_at_far_rim = false;

    u32 spot_hits_pos_x = 0u;
    u32 spot_hits_neg_x = 0u;
    u32 far_bonfire_hits = 0u;
    u32 cpu_non_empty = 0u;
    u32 cpu_total_written = 0u;
    u32 cpu_max_per_cluster = 0u;
    for (u32 c = 0u; c < kTotalClusters; ++c) {
        const u32 tiles_xy = kClusterTilesX * kClusterTilesY;
        const u32 tz = c / tiles_xy;
        const u32 rem = c - tz * tiles_xy;
        const u32 ty = rem / kClusterTilesX;
        const u32 tx = rem - ty * kClusterTilesX;

        const ClusterViewAabb box = ComputeClusterViewAabb(
            tx, ty, tz, kClusterTilesX, kClusterTilesY, kClusterSlicesZ, dp, inv_proj_x, inv_proj_y,
            true);
        std::vector<u32> expected;
        for (u32 li = 0u; li < static_cast<u32>(case_a.size()); ++li) {
            if ((case_a[li].meta[0] & kClusterLightFlagMuted) != 0u) continue;
            const std::array<float, 3> center = {case_a[li].pos_view_radius[0],
                                                 case_a[li].pos_view_radius[1],
                                                 case_a[li].pos_view_radius[2]};
            const float radius = case_a[li].pos_view_radius[3];
            const auto lt = static_cast<ClusteredLightType>(case_a[li].meta[0] & kClusterLightTypeMask);
            const float cull_r = ComputeClusterLightCullRadius(lt, radius, case_a[li].spot_dir_cos[3]);
            if (!TestSphereVsClusterAabb(center, cull_r, box)) continue;
            if (lt == ClusteredLightType::SpotPhysical || lt == ClusteredLightType::SpotLegacy) {
                const std::array<float, 3> sdir = {case_a[li].spot_dir_cos[0],
                                                   case_a[li].spot_dir_cos[1],
                                                   case_a[li].spot_dir_cos[2]};
                if (!TestSpotConeVsClusterAabb(center, sdir, radius, case_a[li].spot_dir_cos[3], box)) {
                    continue;
                }
            }
            expected.push_back(li);
        }

        assert(grid[c].count == expected.size());
        assert(grid[c].offset + ((grid[c].count + 1u) >> 1u) <= kIndicesBufWords);
        if (grid[c].count > 0u) {
            ++cpu_non_empty;
            cpu_total_written += grid[c].count;
            cpu_max_per_cluster = std::max(cpu_max_per_cluster, grid[c].count);
        }
        for (u32 k = 0u; k < grid[c].count; ++k) {
            const u32 lid = unpack_idx(indices, grid[c].offset, k);
            assert(lid == expected[k]);
            assert(lid != 1u && lid != 2u);
            if (lid == 3u) {
                if (tx >= kClusterTilesX / 2u) ++spot_hits_pos_x;
                else if (tx <= 3u) ++spot_hits_neg_x;
            }
            if (lid == 4u) ++far_bonfire_hits;
            if (c == rim_cidx && lid == 5u) found_spot_legacy_at_far_rim = true;
        }
    }
    assert(st.non_empty_clusters == cpu_non_empty);
    assert(st.total_indices_written == cpu_total_written);
    assert(st.max_lights_per_cluster == cpu_max_per_cluster);
    assert(spot_hits_pos_x > 0u);
    assert(spot_hits_neg_x == 0u);
    assert(far_bonfire_hits > 0u);
    assert(found_spot_legacy_at_far_rim);

    // Case A2: Fast-path without `kClusterCullFlagWriteStats` leaves `stats_buf` zeroed while
    // writing identical grid & packed u16 indices.
    dispatch(case_a, kClusterMaxLightsPerCluster, kIndicesBufWords, kIndicesBufWords, 0u);
    std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
    assert(st.non_empty_clusters == 0u && st.total_indices_written == 0u);
    assert(grid[rim_cidx].count > 0u);

    // Case B: Strict `max_indices` (u32 word cap) overflow guard + canary OOB proof.
    std::vector<GpuClusteredLight> case_b(10);
    for (auto& l : case_b) {
        l.pos_view_radius[2] = 50.0f;
        l.pos_view_radius[3] = 5000.0f;
        l.spot_dir_cos[2] = 1.0f;
        l.spot_dir_cos[3] = -1.0f;
        l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);
    }
    // Cluster 0 owns words `[0..63]`, cluster 1 starts at word `64`. Cap at 3 words -> cluster 0
    // writes exactly 6 lights (3 packed u32 words), all other clusters write 0, canary untouched!
    constexpr u32 kTinyMaxWords = 3u;
    dispatch(case_b, kClusterMaxLightsPerCluster, kTinyMaxWords, kTinyMaxWords);
    std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
    assert(st.total_indices_allocated == kTotalClusters * 10u);
    assert(st.total_indices_written == kTinyMaxWords * 2u);
    assert(st.overflow_count == (kTotalClusters * 10u) - (kTinyMaxWords * 2u));
    for (u32 c = 0u; c < kTotalClusters; ++c) {
        assert(grid[c].offset + ((grid[c].count + 1u) >> 1u) <= kTinyMaxWords);
    }
    for (u32 i = kTinyMaxWords; i < kTinyMaxWords + 1024u; ++i) {
        assert(indices[i] == 0xDEADBEEFu); // 0 OOB writes!
    }

    // Case C: Packed 2x u16 capacity — 96 and 128 lights in the same cluster MUST have 0 overflow
    // and unpack every even/odd 16-bit light index cleanly in strictly ascending order.
    {
        std::vector<GpuClusteredLight> case_c96(96);
        for (auto& l : case_c96) {
            l.pos_view_radius[0] = 0.0f;
            l.pos_view_radius[1] = 0.0f;
            l.pos_view_radius[2] = 10.0f;
            l.pos_view_radius[3] = 1.5f;
            l.spot_dir_cos[2] = 1.0f;
            l.spot_dir_cos[3] = -1.0f;
            l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, false, false, 0x6au);
        }
        dispatch(case_c96, kClusterMaxLightsPerCluster, kIndicesBufWords);
        std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
        assert(st.overflow_count == 0u);
        assert(st.per_cluster_clamped == 0u);
        assert(st.max_lights_per_cluster == 96u);

        std::vector<GpuClusteredLight> case_c128(kClusterMaxLightsPerCluster);
        for (auto& l : case_c128) {
            l.pos_view_radius[0] = 0.0f;
            l.pos_view_radius[1] = 0.0f;
            l.pos_view_radius[2] = 10.0f;
            l.pos_view_radius[3] = 1.5f;
            l.spot_dir_cos[2] = 1.0f;
            l.spot_dir_cos[3] = -1.0f;
            l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, false, false, 0x6au);
        }
        dispatch(case_c128, kClusterMaxLightsPerCluster, kIndicesBufWords);
        std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
        assert(st.overflow_count == 0u);
        assert(st.per_cluster_clamped == 0u);
        assert(st.max_lights_per_cluster == kClusterMaxLightsPerCluster);
        u32 verified_full_clusters = 0u;
        for (u32 c = 0u; c < kTotalClusters; ++c) {
            if (grid[c].count == kClusterMaxLightsPerCluster) {
                ++verified_full_clusters;
                for (u32 k = 0u; k < kClusterMaxLightsPerCluster; ++k) {
                    assert(unpack_idx(indices, grid[c].offset, k) == k);
                }
            }
        }
        assert(verified_full_clusters > 0u);
    }

    // Case D: Strict `max_per_cluster = 128` cap guard across 3 LDS batches (144 lights = 64+64+16).
    {
        std::vector<GpuClusteredLight> case_d(144);
        for (auto& l : case_d) {
            l.pos_view_radius[0] = 0.0f;
            l.pos_view_radius[1] = 0.0f;
            l.pos_view_radius[2] = 10.0f;
            l.pos_view_radius[3] = 1.5f;
            l.spot_dir_cos[2] = 1.0f;
            l.spot_dir_cos[3] = -1.0f;
            l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, false, false, 0x6au);
        }
        dispatch(case_d, kClusterMaxLightsPerCluster, kIndicesBufWords);
        std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
        assert(st.max_lights_per_cluster == kClusterMaxLightsPerCluster);
        assert(st.per_cluster_clamped > 0u);
        assert(st.overflow_count >= st.per_cluster_clamped * (144u - kClusterMaxLightsPerCluster));
    }

    // Case E: `kClusterCullFlagSkipShadowed` skips shadowed lights (`[100..139]`) so 100 unshadowed
    // + 40 shadowed lights stay well below the 128 cap with 0 overflow and 0 shadowed indices.
    {
        std::vector<GpuClusteredLight> case_e(140);
        for (u32 i = 0u; i < 140u; ++i) {
            auto& l = case_e[i];
            l.pos_view_radius[0] = 0.0f;
            l.pos_view_radius[1] = 0.0f;
            l.pos_view_radius[2] = 10.0f;
            l.pos_view_radius[3] = 1.5f;
            l.spot_dir_cos[2] = 1.0f;
            l.spot_dir_cos[3] = -1.0f;
            const bool shadowed = (i >= 100u);
            l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, shadowed, false,
                                              shadowed ? 0x6bu : 0x6au);
        }
        dispatch(case_e, kClusterMaxLightsPerCluster, kIndicesBufWords, kIndicesBufWords,
                 kClusterCullFlagWriteStats);
        std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
        assert(st.per_cluster_clamped > 0u && st.overflow_count > 0u);

        dispatch(case_e, kClusterMaxLightsPerCluster, kIndicesBufWords, kIndicesBufWords,
                 kClusterCullFlagWriteStats | kClusterCullFlagSkipShadowed);
        std::memcpy(&st, stats_rb_buf.mapped_data.data(), sizeof(st));
        assert(st.overflow_count == 0u);
        assert(st.per_cluster_clamped == 0u);
        assert(st.max_lights_per_cluster == 100u);
        for (u32 c = 0u; c < kTotalClusters; ++c) {
            for (u32 k = 0u; k < grid[c].count; ++k) {
                assert(unpack_idx(indices, grid[c].offset, k) < 100u);
            }
        }
    }

    std::printf(
        "[clustered-lights-test] Vulkan compute cull (fixed-stride packed u16 + LDS parity, !WriteStats fast path, SpotLegacy far-rim, overflow OOB, cap128, SkipShadowed) PASS\n");
}

void TestSeqRingSyncAndNoDoublePush() {
    struct MockSnap {
        u64 seq{0u};
        u32 cam_frame{0u};
        u32 light_count{0u};
    };

    ClusteredLightSeqRing<MockSnap, 16u> ring;
    using FetchRes = ClusteredLightSeqRing<MockSnap, 16u>::FetchResult;

    MockSnap out{};
    assert(ring.FetchBySeq(1u, out) == FetchRes::Empty);
    assert(ring.FetchBySeq(0u, out) == FetchRes::Empty);

    // 1. CPU 1 running 3 frames ahead of CPU 3: exact `seq` sync returns exact camera frame (0 lag).
    const u64 s1 = ring.Publish(MockSnap{.cam_frame = 101u, .light_count = 40u});
    const u64 s2 = ring.Publish(MockSnap{.cam_frame = 102u, .light_count = 41u});
    const u64 s3 = ring.Publish(MockSnap{.cam_frame = 103u, .light_count = 42u});
    const u64 s4 = ring.Publish(MockSnap{.cam_frame = 104u, .light_count = 43u});
    assert(s1 == 1u && s2 == 2u && s3 == 3u && s4 == 4u);

    assert(ring.FetchBySeq(s1, out) == FetchRes::ExactSeq);
    assert(out.seq == s1 && out.cam_frame == 101u && out.light_count == 40u);
    assert(ring.FetchBySeq(s2, out) == FetchRes::ExactSeq);
    assert(out.seq == s2 && out.cam_frame == 102u);

    // 2. Interleaved unrendered menu/loading frames (5 frames skipped by LightAcc):
    // jumping directly from `s2` to `s10` returns exact `s10` with 0 FIFO backlog lag and 0 drops!
    for (u32 k = 0u; k < 5u; ++k) {
        (void)ring.Publish(MockSnap{.cam_frame = 200u + k, .light_count = 0u});
    }
    const u64 s_resume = ring.Publish(MockSnap{.cam_frame = 300u, .light_count = 77u});
    assert(ring.FetchBySeq(s_resume, out) == FetchRes::ExactSeq);
    assert(out.seq == s_resume && out.cam_frame == 300u && out.light_count == 77u);
    assert(ring.Overwrites() == 0u);

    // 3. Unbound fallback (`target_seq == 0`, e.g. module 06 disabled) MUST grab NEWEST, never oldest!
    const u64 s_new1 = ring.Publish(MockSnap{.cam_frame = 301u, .light_count = 11u});
    const u64 s_new2 = ring.Publish(MockSnap{.cam_frame = 302u, .light_count = 22u});
    assert(ring.FetchBySeq(0u, out) == FetchRes::LatestUnbound);
    assert(out.seq == s_new2 && out.cam_frame == 302u && out.light_count == 22u);
    (void)s_new1;

    // 4. Evicted `target_seq` (>16 frames old) returns `MissFallbackLatest` with NEWEST snapshot.
    u64 newest_seq = 0u;
    for (u32 k = 0u; k < 20u; ++k) {
        newest_seq = ring.Publish(MockSnap{.cam_frame = 400u + k, .light_count = k});
    }
    assert(ring.FetchBySeq(s1, out) == FetchRes::MissFallbackLatest);
    assert(out.seq == newest_seq && out.cam_frame == 419u);

    // 5. No-double-push state machine (`0x22a5ccd` compacts `count -> 0`, jumps to `0x22a6037`):
    u64 captured_rbp = 0u;
    constexpr u64 kFrameRbp = 0x7ffe00123400ULL;
    // Main capture at 0x22a5ccd records `captured_rbp` and compacts count -> 0.
    captured_rbp = kFrameRbp;
    // Fall-through to 0x22a6037 on the same stack frame MUST suppress the duplicate empty push
    // and reset `captured_rbp` to 0.
    assert(ShouldSuppressEmptyClusteredCapture(captured_rbp, kFrameRbp) == true);
    assert(captured_rbp == 0u);
    // Next frame at the EXACT same `rbp` with genuinely 0 lights (skipping 0x22a5ccd) MUST NOT be
    // suppressed so the true 0-light snapshot is published.
    assert(ShouldSuppressEmptyClusteredCapture(captured_rbp, kFrameRbp) == false);
    assert(captured_rbp == 0u);
    // Different `rbp` never falsely suppresses either.
    captured_rbp = kFrameRbp;
    assert(ShouldSuppressEmptyClusteredCapture(captured_rbp, kFrameRbp + 0x100ULL) == false);
    assert(captured_rbp == kFrameRbp);

    std::printf("[clustered-lights-test] seq-ring sync & no-double-push guard PASS\n");
}

static void TestFireHeatHazeWarmLightFilter() {
    const float qnan = std::numeric_limits<float>::quiet_NaN();

    // Strongly warm orange-amber flame vertex colors pass without needing a PointLight.
    assert(FireHeatHazeTracker::IsStronglyWarmFlameColor(1.0f, 0.45f, 0.10f));
    assert(FireHeatHazeTracker::IsStronglyWarmFlameColor(1.0f, 0.72f, 0.25f));
    assert(FireHeatHazeTracker::IsStronglyWarmFlameColor(0.85f, 0.30f, 0.04f));
    // White / pale ivory item-loot wisps and cool tints must NOT be treated as strongly warm.
    assert(!FireHeatHazeTracker::IsStronglyWarmFlameColor(1.0f, 1.0f, 1.0f));
    assert(!FireHeatHazeTracker::IsStronglyWarmFlameColor(1.0f, 0.94f, 0.72f));
    assert(!FireHeatHazeTracker::IsStronglyWarmFlameColor(1.0f, 0.90f, 0.62f));
    assert(!FireHeatHazeTracker::IsStronglyWarmFlameColor(0.55f, 0.80f, 1.0f));
    assert(!FireHeatHazeTracker::IsStronglyWarmFlameColor(0.05f, 0.01f, 0.00f));
    assert(!FireHeatHazeTracker::IsStronglyWarmFlameColor(qnan, 0.2f, 0.1f));

    // Active warm fire PointLights (linear HDR bonfires, braziers, torches, sconces) pass.
    assert(FireHeatHazeTracker::IsWarmFirePointLight(2.50f, 0.85f, 0.12f, 8.0f));
    assert(FireHeatHazeTracker::IsWarmFirePointLight(0.80f, 0.45f, 0.12f, 3.0f));
    assert(FireHeatHazeTracker::IsWarmFirePointLight(1.00f, 0.69f, 0.31f, 4.5f));
    // Pale ivory/white item-loot glow, cool moonlight, tiny/dim/NaN lights are rejected.
    assert(!FireHeatHazeTracker::IsWarmFirePointLight(1.00f, 1.00f, 1.00f, 4.0f));
    assert(!FireHeatHazeTracker::IsWarmFirePointLight(1.00f, 0.91f, 0.67f, 2.0f));
    assert(!FireHeatHazeTracker::IsWarmFirePointLight(0.30f, 0.50f, 0.90f, 10.0f));
    assert(!FireHeatHazeTracker::IsWarmFirePointLight(2.00f, 0.50f, 0.08f, 0.25f));
    assert(!FireHeatHazeTracker::IsWarmFirePointLight(0.03f, 0.01f, 0.001f, 4.0f));
    assert(!FireHeatHazeTracker::IsWarmFirePointLight(1.00f, qnan, 0.10f, 4.0f));

    // Snapshot update / Clear linkage sanity check.
    const std::array<WarmFireLight, 1> sample{WarmFireLight{1.0f, 2.0f, 3.0f, 6.0f}};
    FireHeatHazeTracker::Get().UpdateWarmFireLights(sample);
    FireHeatHazeTracker::Get().Clear();
    std::printf("[clustered-lights-test] FireHeatHaze warm-light filter PASS\n");
}

int main() {
    TestEnvVramAndAbi();
    TestLiveShadeGating();
    TestSeqRingSyncAndNoDoublePush();
    TestFireHeatHazeWarmLightFilter();
    TestLogarithmicZSlicing();
    TestGeometryAndSpotExtraction();
    TestSpirvValidation();
    TestVulkanComputeClusterCull();
    std::printf("[clustered-lights-test] ALL PASS\n");
    return 0;
}

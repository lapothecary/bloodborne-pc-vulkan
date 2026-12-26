// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8) Step 2.1 unit & Vulkan compute tests for GPU Clustered Light Culling:
//   1. BB_GPU_CLUSTERED_LIGHTS env parser (default Off = 0, Active = 1, Audit = 2)
//   2. Compact VRAM profile (`<= 6.5 GiB` tight VRAM vs full pool) & std430 ABI `static_assert`
//   3. Logarithmic Z-slicing monotonicity, conservative far slice, and inverse round-trip
//   4. View-space AABB-vs-Sphere, Spot-Cone, and `ExtractSpotConeFromProjRows` edge cases
//   5. `ClassifyLegacyLightAccPsHash` mapping across all `GXLightAcc_*` shader categories
//   6. Live Vulkan compute execution of `CLUSTER_LIGHT_CULL_COMP`:
//        - Exact 3,456-cluster CPU-vs-GPU parity (Point, Spot, Muted, Off-frustum, Distant > 256 m)
//        - Strict `max_indices` overflow guard + canary zone verifying 0 OOB writes
//        - Strict `max_per_cluster` cap guard (`64`) + `per_cluster_clamped` counter
//   7. `spirv-val --target-env vulkan1.3` validation of `CLUSTER_LIGHT_CULL_COMP`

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

#include "bbgpu/shaders/cluster_light_cull_comp.h"
#include "buffers/buffer.h"
#include "render/clustered_light_types.h"
#include "render/scheduler.h"
#include "render/vk_clustered_lights.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

using namespace Vulkan;

static void TestEnvVramAndAbi() {
    // Default Off = 0 in Step 2.1 (0 B VRAM, 0.000 ms CPU/GPU).
    assert(ParseClusteredLightsModeEnv(nullptr) == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("") == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("0") == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("-1") == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("abc") == ClusteredLightsMode::Off);
    assert(ParseClusteredLightsModeEnv("1") == ClusteredLightsMode::Active);
    assert(ParseClusteredLightsModeEnv("2") == ClusteredLightsMode::Audit);
    assert(ParseClusteredLightsModeEnv("7") == ClusteredLightsMode::Active);

    // Compact vs full VRAM profiles.
    const auto full = ComputeClusteredLightPoolProfile(false);
    const auto compact = ComputeClusteredLightPoolProfile(true);
    assert(!full.tight_vram && full.max_lights == 1024u && full.max_cluster_indices == 65536u);
    assert(compact.tight_vram && compact.max_lights == 512u && compact.max_cluster_indices == 32768u);
    assert(full.ring_slots == 4u && compact.ring_slots == 4u);
    assert(full.total_ring_bytes < 2u * 1024u * 1024u);
    assert(compact.total_ring_bytes < 1u * 1024u * 1024u);
    assert(compact.total_ring_bytes < full.total_ring_bytes);

    // Sealed ABI checks.
    static_assert(sizeof(GpuClusteredLight) == 96u);
    static_assert(alignof(GpuClusteredLight) == 16u);
    static_assert(sizeof(GpuClusterGridEntry) == 8u);
    static_assert(sizeof(GpuClusterCullStats) == 128u);
    static_assert(sizeof(GpuClusterCullPushConstants) == 64u);
    static_assert(kTotalClusters == 3456u);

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
        // Geometric midpoint must round-trip back to the exact slice `tz`.
        const float mid = (tz + 1u == kClusterSlicesZ)
                              ? std::sqrt(z0 * dp.z_cluster_far)
                              : std::sqrt(z0 * z1);
        assert(ComputeClusterSliceFromDepth(mid, kClusterSlicesZ, dp) == tz);
        prev_z1 = z1;
    }

    // Clamp boundaries: near, beyond cluster_far (256 m), and near cam_far (3000 m).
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
    // Pointing backwards (-Z): completely behind apex -> culled.
    assert(!TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, -1.0f}, 12.0f, cos30, box));
    // Pointing right (+X) from origin while box is far ahead (+Z): culled.
    const ClusterViewAabb far_z_box{{-0.5f, -0.5f, 20.0f}, {0.5f, 0.5f, 22.0f}};
    assert(!TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {1.0f, 0.0f, 0.0f}, 30.0f, cos30, far_z_box));
    // Past range: culled.
    assert(!TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, 1.0f}, 1.0f, cos30, far_z_box));
    // Obtuse/degenerate cone (`cos_outer = -1`): conservatively accepted.
    assert(TestSpotConeVsClusterAabb({0.0f, 0.0f, 2.0f}, {0.0f, 0.0f, -1.0f}, 1.0f, -1.0f, far_z_box));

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

    // Degenerate zero matrix -> safe conservative fallback.
    const float rz[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ExtractSpotConeFromProjRows(rz, rz, rz, dir_cos);
    assert(dir_cos[3] == -1.0f);
}

static void TestSpirvValidation() {
    // Locate `spirv-val` in PATH or project toolchain.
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

    const std::filesystem::path tmp_spv =
        std::filesystem::temp_directory_path() / "bb_cluster_light_cull_test.spv";
    {
        std::ofstream ofs(tmp_spv, std::ios::binary);
        assert(ofs.good());
        ofs.write(reinterpret_cast<const char*>(CLUSTER_LIGHT_CULL_COMP),
                  static_cast<std::streamsize>(sizeof(CLUSTER_LIGHT_CULL_COMP)));
        assert(ofs.good());
    }
    const std::string cmd = validator + " --target-env vulkan1.3 \"" + tmp_spv.string() + "\"";
    const int rc = std::system(cmd.c_str());
    std::error_code ec;
    std::filesystem::remove(tmp_spv, ec);
    assert(rc == 0);
    std::printf("[clustered-lights-test] spirv-val --target-env vulkan1.3 PASS\n");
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

    static constexpr u32 kMaxLights = 128u;
    static constexpr u32 kIndicesBufElems = 65536u;
    VideoCore::Buffer lights_buf(instance, 0, kMaxLights * sizeof(GpuClusteredLight),
                                 VideoCore::MemoryType::HostUncached, "TestLights");
    VideoCore::Buffer grid_buf(instance, 0, kTotalClusters * sizeof(GpuClusterGridEntry),
                               VideoCore::MemoryType::HostCached, "TestGrid");
    VideoCore::Buffer indices_buf(instance, 0, kIndicesBufElems * sizeof(u32),
                                  VideoCore::MemoryType::HostCached, "TestIndices");
    VideoCore::Buffer stats_buf(instance, 0, sizeof(GpuClusterCullStats),
                                VideoCore::MemoryType::HostCached, "TestStats");

    const auto dp = ComputeClusterDepthParams(0.1f, 3000.0f);
    const float inv_proj_x = 1.0f / 1.0f; // 90 deg horizontal half-FOV = 1.0
    const float inv_proj_y = 1.0f / 1.7777778f;

    auto dispatch = [&](const std::vector<GpuClusteredLight>& lights, u32 max_per_cluster,
                        u32 max_indices, u32 fill_canary_from = 65536u) {
        assert(lights.size() <= kMaxLights);
        if (!lights.empty()) {
            std::memcpy(lights_buf.mapped_data.data(), lights.data(),
                        lights.size() * sizeof(GpuClusteredLight));
            lights_buf.Flush(0u, lights.size() * sizeof(GpuClusteredLight));
        }
        if (fill_canary_from < kIndicesBufElems) {
            auto* idx_ptr = reinterpret_cast<u32*>(indices_buf.mapped_data.data());
            for (u32 i = fill_canary_from; i < kIndicesBufElems; ++i) {
                idx_ptr[i] = 0xDEADBEEFu;
            }
            indices_buf.Flush(0u, kIndicesBufElems * sizeof(u32));
        }

        GpuClusterCullPushConstants pc{};
        pc.tiles_x = kClusterTilesX;
        pc.tiles_y = kClusterTilesY;
        pc.slices_z = kClusterSlicesZ;
        pc.light_count = static_cast<u32>(lights.size());
        pc.max_per_cluster = max_per_cluster;
        pc.max_indices = max_indices;
        pc.flags = kClusterCullFlagYTopPosNdc;
        pc.z_near = dp.z_near;
        pc.z_cluster_far = dp.z_cluster_far;
        pc.cam_far = dp.cam_far;
        pc.inv_proj_x = inv_proj_x;
        pc.inv_proj_y = inv_proj_y;
        pc.log_far_over_near = dp.log_far_over_near;

        const vk::Buffer lh = lights_buf.Handle();
        const vk::Buffer gh = grid_buf.Handle();
        const vk::Buffer ih = indices_buf.Handle();
        const vk::Buffer sh = stats_buf.Handle();
        const vk::Pipeline ph = *pipeline;
        const vk::PipelineLayout plh = *pipe_layout;

        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            cmdbuf.fillBuffer(sh, 0u, sizeof(GpuClusterCullStats), 0u, d);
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
                {sh, 0u, sizeof(GpuClusterCullStats)},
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

            const vk::MemoryBarrier2 post{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post}, d);
        });
        scheduler.Finish();
        grid_buf.Invalidate(0u, kTotalClusters * sizeof(GpuClusterGridEntry));
        indices_buf.Invalidate(0u, kIndicesBufElems * sizeof(u32));
        stats_buf.Invalidate(0u, sizeof(GpuClusterCullStats));
    };

    // Case A: Exact 3,456-cluster CPU vs GPU parity across Point, Muted, Off-frustum, Spot, Distant.
    std::vector<GpuClusteredLight> case_a(5);
    // Light 0: center-screen Physical Point at z=10, r=2
    case_a[0].pos_view_radius[0] = 0.0f;
    case_a[0].pos_view_radius[1] = 0.0f;
    case_a[0].pos_view_radius[2] = 10.0f;
    case_a[0].pos_view_radius[3] = 2.0f;
    case_a[0].spot_dir_cos[2] = 1.0f;
    case_a[0].spot_dir_cos[3] = -1.0f;
    case_a[0].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);

    // Light 1: muted giant Point (must never be added!)
    case_a[1].pos_view_radius[2] = 10.0f;
    case_a[1].pos_view_radius[3] = 500.0f;
    case_a[1].spot_dir_cos[2] = 1.0f;
    case_a[1].spot_dir_cos[3] = -1.0f;
    case_a[1].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, false, true, 0x6au);

    // Light 2: behind-camera Point (must never be added!)
    case_a[2].pos_view_radius[2] = -20.0f;
    case_a[2].pos_view_radius[3] = 5.0f;
    case_a[2].spot_dir_cos[2] = 1.0f;
    case_a[2].spot_dir_cos[3] = -1.0f;
    case_a[2].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);

    // Light 3: narrow Spot pointing +X from (0, 0, 4), r=12, 30 deg half-angle
    case_a[3].pos_view_radius[0] = 0.0f;
    case_a[3].pos_view_radius[1] = 0.0f;
    case_a[3].pos_view_radius[2] = 4.0f;
    case_a[3].pos_view_radius[3] = 12.0f;
    case_a[3].spot_dir_cos[0] = 1.0f;
    case_a[3].spot_dir_cos[1] = 0.0f;
    case_a[3].spot_dir_cos[2] = 0.0f;
    case_a[3].spot_dir_cos[3] = std::cos(30.0f * 3.14159265f / 180.0f);
    case_a[3].meta[0] = PackClusterLightMeta0(ClusteredLightType::SpotPhysical, false, false, 0x67u);

    // Light 4: distant bonfire beyond 256 m (z=500, r=25) -> MUST hit far slice tz==23!
    case_a[4].pos_view_radius[0] = 0.0f;
    case_a[4].pos_view_radius[1] = 0.0f;
    case_a[4].pos_view_radius[2] = 500.0f;
    case_a[4].pos_view_radius[3] = 25.0f;
    case_a[4].spot_dir_cos[2] = 1.0f;
    case_a[4].spot_dir_cos[3] = -1.0f;
    case_a[4].meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, true, false, 0x6bu);

    dispatch(case_a, kClusterMaxLightsPerCluster, kIndicesBufElems);

    GpuClusterCullStats st{};
    std::memcpy(&st, stats_buf.mapped_data.data(), sizeof(st));
    const auto* grid = reinterpret_cast<const GpuClusterGridEntry*>(grid_buf.mapped_data.data());
    const auto* indices = reinterpret_cast<const u32*>(indices_buf.mapped_data.data());

    assert(st.overflow_count == 0u);
    assert(st.per_cluster_clamped == 0u);
    assert(st.non_empty_clusters > 0u);
    assert(st.slice_non_empty[kClusterSlicesZ - 1u] > 0u); // Light 4 at z=500m preserved!

    u32 spot_hits_pos_x = 0u;
    u32 spot_hits_neg_x = 0u;
    u32 far_bonfire_hits = 0u;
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
            if (!TestSphereVsClusterAabb(center, radius, box)) continue;
            const u32 lt = case_a[li].meta[0] & kClusterLightTypeMask;
            if (lt == static_cast<u32>(ClusteredLightType::SpotPhysical) ||
                lt == static_cast<u32>(ClusteredLightType::SpotLegacy)) {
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
        assert(grid[c].offset + grid[c].count <= kIndicesBufElems);
        for (u32 k = 0u; k < grid[c].count; ++k) {
            const u32 lid = indices[grid[c].offset + k];
            assert(lid == expected[k]);
            assert(lid != 1u && lid != 2u); // Muted and behind-camera lights never emitted!
            if (lid == 3u) {
                if (tx >= kClusterTilesX / 2u) ++spot_hits_pos_x;
                else if (tx <= 3u) ++spot_hits_neg_x;
            }
            if (lid == 4u) ++far_bonfire_hits;
        }
    }
    assert(spot_hits_pos_x > 0u);
    assert(spot_hits_neg_x == 0u);
    assert(far_bonfire_hits > 0u);

    // Case B: Strict `max_indices` overflow guard + canary OOB proof.
    std::vector<GpuClusteredLight> case_b(10);
    for (auto& l : case_b) {
        l.pos_view_radius[2] = 50.0f;
        l.pos_view_radius[3] = 5000.0f; // covers every single cluster
        l.spot_dir_cos[2] = 1.0f;
        l.spot_dir_cos[3] = -1.0f;
        l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointPhysical, false, false, 0x65u);
    }
    constexpr u32 kTinyMaxIndices = 16u;
    dispatch(case_b, kClusterMaxLightsPerCluster, kTinyMaxIndices, kTinyMaxIndices);
    std::memcpy(&st, stats_buf.mapped_data.data(), sizeof(st));
    assert(st.total_indices_allocated == kTotalClusters * 10u);
    assert(st.total_indices_written == kTinyMaxIndices);
    assert(st.overflow_count == (kTotalClusters * 10u) - kTinyMaxIndices);
    for (u32 c = 0u; c < kTotalClusters; ++c) {
        assert(grid[c].offset + grid[c].count <= kTinyMaxIndices);
    }
    for (u32 i = kTinyMaxIndices; i < kTinyMaxIndices + 1024u; ++i) {
        assert(indices[i] == 0xDEADBEEFu); // 0 OOB writes!
    }

    // Case C: Strict `max_per_cluster = 64` cap guard (80 overlapping lights).
    std::vector<GpuClusteredLight> case_c(80);
    for (auto& l : case_c) {
        l.pos_view_radius[0] = 0.0f;
        l.pos_view_radius[1] = 0.0f;
        l.pos_view_radius[2] = 10.0f;
        l.pos_view_radius[3] = 1.5f;
        l.spot_dir_cos[2] = 1.0f;
        l.spot_dir_cos[3] = -1.0f;
        l.meta[0] = PackClusterLightMeta0(ClusteredLightType::PointLegacy, false, false, 0x6au);
    }
    dispatch(case_c, kClusterMaxLightsPerCluster, kIndicesBufElems);
    std::memcpy(&st, stats_buf.mapped_data.data(), sizeof(st));
    assert(st.max_lights_per_cluster == kClusterMaxLightsPerCluster);
    assert(st.per_cluster_clamped > 0u);
    assert(st.overflow_count >= st.per_cluster_clamped * (80u - kClusterMaxLightsPerCluster));

    std::printf("[clustered-lights-test] Vulkan compute cull (parity + overflow OOB + cap64) PASS\n");
}

int main() {
    TestEnvVramAndAbi();
    TestLogarithmicZSlicing();
    TestGeometryAndSpotExtraction();
    TestSpirvValidation();
    TestVulkanComputeClusterCull();
    std::printf("[clustered-lights-test] ALL PASS\n");
    return 0;
}

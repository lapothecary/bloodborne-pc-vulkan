// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Compute SSR v2 (AAA FidelityFX SSSR-Style Architecture).
#include "render/vk_native_ssr.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/native_ssr_composite_frag.h"
#include "bbgpu/shaders/native_ssr_hiz_comp.h"
#include "bbgpu/shaders/native_ssr_radiance_spd_comp.h"
#include "bbgpu/shaders/native_ssr_resolve_full_comp.h"
#include "bbgpu/shaders/native_ssr_resolve_half_comp.h"
#include "bbgpu/shaders/native_ssr_trace_full_comp.h"
#include "bbgpu/shaders/native_ssr_trace_half_comp.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

struct SsrHiZPush {
    u32 mip0_w, mip0_h;
    u32 mip1_w, mip1_h;
    u32 mip2_w, mip2_h;
    u32 mip3_w, mip3_h;
    u32 mip4_w, mip4_h;
    u32 tile_w, tile_h;
    u32 gen_mips;
    u32 flags;
    u32 half_list_off;
    u32 active_list_off;
};
static_assert(sizeof(SsrHiZPush) == 64u);

struct SsrRadPush {
    u32 mip0_w, mip0_h;
    u32 mip1_w, mip1_h;
    u32 mip2_w, mip2_h;
    u32 mip3_w, mip3_h;
    u32 mip4_w, mip4_h;
    float inv_mip0_w, inv_mip0_h;
    u32 gen_mips;
    u32 pad0;
};
static_assert(sizeof(SsrRadPush) == 56u);

struct SsrTracePush {
    u32 dst_w;
    u32 dst_h;
    u32 full_w;
    u32 full_h;
    u32 d0_offset;
    u32 flags;
    u32 hiz_max_mip;
    u32 rad_max_mip;
    u32 list_off;
    u32 frame_idx;
};
static_assert(sizeof(SsrTracePush) == 40u);

struct SsrResolveUbo {
    float reproject[12];    // 3x4 rows: prev_view * cur_inv_view
    float cur_proj[4];      // x_scale, y_scale (+y down), z_scale, z_offset
    float prev_proj[4];     // previous frame projection
    float jitter_params[4]; // xy = cur_jitter_uv, zw = prev_jitter_uv
    u32 dims_flags[4];      // x=dst_w, y=dst_h, z=tile_w, w=tile_h
    u32 ctrl[4];            // x=active_list_off, y=flags, z=cam_speed_bits, w=0
};
static_assert(sizeof(SsrResolveUbo) == 128u);

struct SsrCompPush {
    u32 d0_offset;
    u32 d1_offset;
    u32 flags;
    u32 tile_dims_packed;
};
static_assert(sizeof(SsrCompPush) == 16u);

bool SsrTemporalEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SSR_TEMPORAL");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

bool SsrGgxEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SSR_GGX");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

bool CreateDeviceBuffer(VmaAllocator allocator, VkDeviceSize size, VkBufferUsageFlags usage,
                        VkBuffer& out_buf, VmaAllocation& out_alloc) {
    const VkBufferCreateInfo bci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VmaAllocationCreateInfo aci{
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    return vmaCreateBuffer(allocator, &bci, &aci, &out_buf, &out_alloc, nullptr) == VK_SUCCESS;
}

void MultiplyAffine3x4(const std::array<float, 12>& a, const std::array<float, 12>& b,
                       float out[12]) noexcept {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = (c == 3) ? a[r * 4 + 3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                sum += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = sum;
        }
    }
}

} // namespace

NativeSsr::NativeSsr(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_} {}

NativeSsr::~NativeSsr() {
    DestroyBuffers();
}

void NativeSsr::DestroyBuffers() {
    const VmaAllocator allocator = instance.GetAllocator();
    if (indirect_buf != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, indirect_buf, indirect_alloc);
        indirect_buf = VK_NULL_HANDLE;
        indirect_alloc = VK_NULL_HANDLE;
    }
    if (tile_list_buf != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, tile_list_buf, tile_list_alloc);
        tile_list_buf = VK_NULL_HANDLE;
        tile_list_alloc = VK_NULL_HANDLE;
    }
    if (resolve_ubo_buf != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, resolve_ubo_buf, resolve_ubo_alloc);
        resolve_ubo_buf = VK_NULL_HANDLE;
        resolve_ubo_alloc = VK_NULL_HANDLE;
    }
    max_tile_count = 0u;
}

bool NativeSsr::EnsureInit() {
    if (initialized) {
        return true;
    }
    if (init_failed) {
        return false;
    }
    const vk::Device device = instance.GetDevice();

    trilinear_sampler = Check<"create native ssr trilinear sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 16.0f,
    }));

    // 1. Hi-Z Min-Depth Pyramid + Tile Classifier Compute Pipeline (native_ssr_hiz.comp)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 11> bindings{{
            {.binding = 0,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,  .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 7,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 8,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 9,  .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 10, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        hiz_ds_layout = Check<"create native ssr hiz ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(SsrHiZPush),
        };
        const vk::DescriptorSetLayout dsl = *hiz_ds_layout;
        hiz_layout = Check<"create native ssr hiz pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule mod = CompileSPV(NATIVE_SSR_HIZ_COMP, device);
        hiz_pipeline = Check<"create native ssr hiz pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod, .pName = "main"},
                    .layout = *hiz_layout,
                }));
        device.destroyShaderModule(mod);
    }

    // 2. Pre-VFX Glossy Radiance Pyramid Compute Pipeline (native_ssr_radiance_spd.comp)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 7> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eSampler,      .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        rad_ds_layout = Check<"create native ssr rad ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(SsrRadPush),
        };
        const vk::DescriptorSetLayout dsl = *rad_ds_layout;
        rad_layout = Check<"create native ssr rad pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule mod = CompileSPV(NATIVE_SSR_RADIANCE_SPD_COMP, device);
        rad_pipeline = Check<"create native ssr rad pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod, .pName = "main"},
                    .layout = *rad_layout,
                }));
        device.destroyShaderModule(mod);
    }

    // 3. Indirect Tile-Culled Hi-Z DDA + GGX VNDF Raymarch Pipelines (Full + Half Tile)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 10> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5, .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6, .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 7, .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 8, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 9, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        trace_ds_layout = Check<"create native ssr trace ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(SsrTracePush),
        };
        const vk::DescriptorSetLayout dsl = *trace_ds_layout;
        trace_layout = Check<"create native ssr trace pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule mod_full = CompileSPV(NATIVE_SSR_TRACE_FULL_COMP, device);
        trace_full_pipeline = Check<"create native ssr trace full pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod_full, .pName = "main"},
                    .layout = *trace_layout,
                }));
        device.destroyShaderModule(mod_full);

        const vk::ShaderModule mod_half = CompileSPV(NATIVE_SSR_TRACE_HALF_COMP, device);
        trace_half_pipeline = Check<"create native ssr trace half pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod_half, .pName = "main"},
                    .layout = *trace_layout,
                }));
        device.destroyShaderModule(mod_half);
    }

    // 4. Indirect Active-Tile Spatiotemporal Resolve Pipelines (Full-Res Ultra + Half-Res Standard)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 14> bindings{{
            {.binding = 0,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 7,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 8,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 9,  .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 10, .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 11, .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 12, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 13, .descriptorType = vk::DescriptorType::eUniformBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        resolve_ds_layout = Check<"create native ssr resolve ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::DescriptorSetLayout dsl = *resolve_ds_layout;
        resolve_layout = Check<"create native ssr resolve pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule mod_full = CompileSPV(NATIVE_SSR_RESOLVE_FULL_COMP, device);
        resolve_full_pipeline = Check<"create native ssr resolve full pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod_full, .pName = "main"},
                    .layout = *resolve_layout,
                }));
        device.destroyShaderModule(mod_full);

        const vk::ShaderModule mod_half = CompileSPV(NATIVE_SSR_RESOLVE_HALF_COMP, device);
        resolve_half_pipeline = Check<"create native ssr resolve half pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod_half, .pName = "main"},
                    .layout = *resolve_layout,
                }));
        device.destroyShaderModule(mod_half);
    }

    // 5. Energy-Conserving PBR Composite Graphics Pipeline Layout (native_ssr_composite.frag)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 12> bindings{{
            {.binding = 0,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 2,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 3,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 4,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 5,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 6,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 7,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 8,  .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 9,  .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 10, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 11, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};
        comp_ds_layout = Check<"create native ssr comp ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(SsrCompPush),
        };
        const vk::DescriptorSetLayout dsl = *comp_ds_layout;
        comp_layout = Check<"create native ssr comp pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        comp_vs = vk::UniqueShaderModule(CompileSPV(FULLSCREEN_VERT, device), device);
        comp_fs = vk::UniqueShaderModule(CompileSPV(NATIVE_SSR_COMPOSITE_FRAG, device), device);
    }

    initialized = true;
    return true;
}

bool NativeSsr::EnsureTargets(u32 full_w, u32 full_h, bool ultra_mode) {
    const u32 half_w = std::max(full_w / 2u, 16u);
    const u32 half_h = std::max(full_h / 2u, 16u);
    const u32 tw = ultra_mode ? full_w : half_w;
    const u32 th = ultra_mode ? full_h : half_h;
    const u32 tile_w = (full_w + 15u) / 16u;
    const u32 tile_h = (full_h + 15u) / 16u;

    if (allocated_full_w == full_w && allocated_full_h == full_h &&
        allocated_ultra == ultra_mode && hiz_full_view && rad_full_view && raw_trace_view &&
        history_view[0] && tile_mask_view[0] && indirect_buf != VK_NULL_HANDLE) {
        return true;
    }

    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    u32 mips = 1u;
    u32 mw = half_w;
    u32 mh = half_h;
    while (mips < kPyramidMips && (mw > 1u || mh > 1u)) {
        mw = std::max(mw / 2u, 1u);
        mh = std::max(mh / 2u, 1u);
        ++mips;
    }

    // Release old views, images, and buffers cleanly.
    hiz_full_view.reset();
    rad_full_view.reset();
    raw_trace_view.reset();
    raw_hit_view.reset();
    for (auto& v : hiz_mip_views) {
        v.reset();
    }
    for (auto& v : rad_mip_views) {
        v.reset();
    }
    for (u32 i = 0u; i < 2u; ++i) {
        history_view[i].reset();
        meta_view[i].reset();
        tile_mask_view[i].reset();
    }
    DestroyBuffers();

    hiz_pyramid = VideoCore::HostImage(device, allocator);
    hiz_pyramid.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR32Sfloat,
        .extent = {half_w, half_h, 1u},
        .mipLevels = mips,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    hiz_full_view = Check<"create native ssr hiz full view">(device.createImageViewUnique({
        .image = vk::Image(hiz_pyramid),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR32Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, mips, 0u, 1u},
    }));

    rad_pyramid = VideoCore::HostImage(device, allocator);
    rad_pyramid.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {half_w, half_h, 1u},
        .mipLevels = mips,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    rad_full_view = Check<"create native ssr rad full view">(device.createImageViewUnique({
        .image = vk::Image(rad_pyramid),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, mips, 0u, 1u},
    }));

    for (u32 m = 0u; m < kPyramidMips; ++m) {
        const u32 level = std::min(m, mips - 1u);
        const u32 lw = std::max(half_w >> level, 1u);
        const u32 lh = std::max(half_h >> level, 1u);
        hiz_mip_extents[m] = vk::Extent2D{lw, lh};
        rad_mip_extents[m] = vk::Extent2D{lw, lh};
        hiz_mip_views[m] = Check<"create native ssr hiz mip view">(device.createImageViewUnique({
            .image = vk::Image(hiz_pyramid),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, level, 1u, 0u, 1u},
        }));
        rad_mip_views[m] = Check<"create native ssr rad mip view">(device.createImageViewUnique({
            .image = vk::Image(rad_pyramid),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, level, 1u, 0u, 1u},
        }));
    }

    auto create_2d = [&](VideoCore::HostImage& img, vk::UniqueImageView& view, vk::Format fmt,
                         u32 iw, u32 ih) {
        img = VideoCore::HostImage(device, allocator);
        img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = fmt,
            .extent = {iw, ih, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check<"create native ssr 2d view">(device.createImageViewUnique({
            .image = vk::Image(img),
            .viewType = vk::ImageViewType::e2D,
            .format = fmt,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        }));
    };

    create_2d(raw_trace_img, raw_trace_view, vk::Format::eR16G16B16A16Sfloat, tw, th);
    create_2d(raw_hit_img, raw_hit_view, vk::Format::eR16Sfloat, tw, th);
    for (u32 i = 0u; i < 2u; ++i) {
        create_2d(history_img[i], history_view[i], vk::Format::eR16G16B16A16Sfloat, tw, th);
        create_2d(meta_img[i], meta_view[i], vk::Format::eR16G16Sfloat, tw, th);
        create_2d(tile_mask_img[i], tile_mask_view[i], vk::Format::eR8Uint, tile_w, tile_h);
    }

    const u32 num_tiles = std::max(tile_w * tile_h, 1u);
    const VkDeviceSize tile_list_bytes = VkDeviceSize(num_tiles) * 3u * sizeof(u32);
    if (!CreateDeviceBuffer(allocator, 48u,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            indirect_buf, indirect_alloc) ||
        !CreateDeviceBuffer(allocator, tile_list_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            tile_list_buf, tile_list_alloc) ||
        !CreateDeviceBuffer(allocator, sizeof(SsrResolveUbo),
                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            resolve_ubo_buf, resolve_ubo_alloc)) {
        DestroyBuffers();
        return false;
    }

    max_tile_count = num_tiles;
    trace_extent = vk::Extent2D{tw, th};
    tile_extent = vk::Extent2D{tile_w, tile_h};
    allocated_full_w = full_w;
    allocated_full_h = full_h;
    allocated_mips = mips;
    allocated_ultra = ultra_mode;
    targets_primed = false;
    has_prev_frame = false;
    ping_pong = 0u;
    return true;
}

void NativeSsr::ReleaseDisabledTargets() {
    if (BbSettings::EffectiveSsrMode() != 0 && BbSettings::EffectiveRtReflectionsMode() == 0) {
        return;
    }
    if (!hiz_full_view && !rad_full_view && !raw_trace_view && indirect_buf == VK_NULL_HANDLE) {
        return;
    }
    scheduler.Finish();
    hiz_full_view.reset();
    rad_full_view.reset();
    raw_trace_view.reset();
    raw_hit_view.reset();
    for (auto& v : hiz_mip_views) {
        v.reset();
    }
    for (auto& v : rad_mip_views) {
        v.reset();
    }
    for (u32 i = 0u; i < 2u; ++i) {
        history_view[i].reset();
        meta_view[i].reset();
        tile_mask_view[i].reset();
        history_img[i] = VideoCore::HostImage{};
        meta_img[i] = VideoCore::HostImage{};
        tile_mask_img[i] = VideoCore::HostImage{};
    }
    hiz_pyramid = VideoCore::HostImage{};
    rad_pyramid = VideoCore::HostImage{};
    raw_trace_img = VideoCore::HostImage{};
    raw_hit_img = VideoCore::HostImage{};
    DestroyBuffers();
    allocated_full_w = 0u;
    allocated_full_h = 0u;
    allocated_mips = 0u;
    allocated_ultra = false;
    targets_primed = false;
    has_prev_frame = false;
}

vk::Pipeline NativeSsr::GetOrCreateCompositePipeline(vk::Format color_format) {
    if (const auto it = comp_pipelines.find(color_format); it != comp_pipelines.end()) {
        return *it->second;
    }
    const vk::Device device = instance.GetDevice();
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex,   .module = *comp_vs, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment, .module = *comp_fs, .pName = "main"},
    }};
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo rs{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    // Signed FP16 additive delta blend: dst_rgb = dst_rgb + src_rgb (preserve dst_a untouched).
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = vk::BlendFactor::eOne,
        .dstColorBlendFactor = vk::BlendFactor::eOne,
        .colorBlendOp = vk::BlendOp::eAdd,
        .srcAlphaBlendFactor = vk::BlendFactor::eZero,
        .dstAlphaBlendFactor = vk::BlendFactor::eOne,
        .alphaBlendOp = vk::BlendOp::eAdd,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = 1,
        .pAttachments = &cb_att,
    };
    const std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = u32(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rend_info{
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    vk::GraphicsPipelineCreateInfo pci{
        .pNext = &rend_info,
        .stageCount = u32(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = *comp_layout,
    };
    auto pipe = Check<"create native ssr composite pipeline">(device.createGraphicsPipelineUnique({}, pci));
    const vk::Pipeline handle = *pipe;
    comp_pipelines.emplace(color_format, std::move(pipe));
    return handle;
}

void NativeSsr::Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                        const NativeSsrInputs& in, int mode, bool spec_ao_on,
                        const CameraMotion::SsrCameraSnapshot& cam, vk::Image proxy_img,
                        u32 proxy_w, u32 proxy_h) {
    if (mode <= 0 || !in.valid || !EnsureInit()) {
        return;
    }
    if (BbSettings::Get().dbg_bisect_skip_native_ssr.load(std::memory_order_relaxed)) [[unlikely]] {
        return;
    }
    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 64u && proxy_h >= 64u);
    const u32 w = use_proxy ? proxy_w : hdr_image.info.size.width;
    const u32 h = use_proxy ? proxy_h : hdr_image.info.size.height;
    if (w < 64u || h < 64u || !hdr_view || !in.depth_view || !in.gloss_view || !in.normal_view ||
        !in.spec_view || !in.ao_view || !in.env_view || !in.ssbo1_info.buffer ||
        !in.ssbo2_info.buffer) {
        return;
    }

    const bool ultra_mode = (mode >= 2);
    if (!EnsureTargets(w, h, ultra_mode)) {
        return;
    }
    const vk::Pipeline comp_pipe = GetOrCreateCompositePipeline(hdr_image.info.pixel_format);
    if (!comp_pipe) {
        return;
    }

    const u32 f_idx = frame_counter++;
    const u32 parity = f_idx & 1u;
    const u32 cur_slot = ping_pong & 1u;
    const u32 prev_slot = cur_slot ^ 1u;
    ping_pong ^= 1u;

    const bool temporal_on = SsrTemporalEnabled();
    const bool ggx_on = SsrGgxEnabled();

    // Build Resolve UBO with exact CameraMotion reprojection, jitter compensation, and cut detection.
    SsrResolveUbo res_ubo{};
    bool hist_valid = false;
    float cam_speed = 0.0f;
    if (cam.valid) {
        std::memcpy(res_ubo.cur_proj, cam.proj.data(), sizeof(res_ubo.cur_proj));
        res_ubo.jitter_params[0] = cam.jitter[0] / float(w);
        res_ubo.jitter_params[1] = cam.jitter[1] / float(h);
        if (temporal_on && has_prev_frame && prev_cam.valid && targets_primed) {
            const float dx = cam.inv_view[3] - prev_cam.inv_view[3];
            const float dy = cam.inv_view[7] - prev_cam.inv_view[7];
            const float dz = cam.inv_view[11] - prev_cam.inv_view[11];
            const float pos_delta = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float fwd_dot = cam.inv_view[2] * prev_cam.inv_view[2] +
                                  cam.inv_view[6] * prev_cam.inv_view[6] +
                                  cam.inv_view[10] * prev_cam.inv_view[10];
            const float proj_diff = std::max(std::abs(cam.proj[0] - prev_cam.proj[0]),
                                             std::abs(cam.proj[1] - prev_cam.proj[1]));
            if (std::isfinite(pos_delta) && std::isfinite(fwd_dot) && pos_delta < 4.0f &&
                fwd_dot > 0.70f && proj_diff < 0.25f) {
                MultiplyAffine3x4(prev_cam.view, cam.inv_view, res_ubo.reproject);
                std::memcpy(res_ubo.prev_proj, prev_cam.proj.data(), sizeof(res_ubo.prev_proj));
                res_ubo.jitter_params[2] = prev_cam.jitter[0] / float(w);
                res_ubo.jitter_params[3] = prev_cam.jitter[1] / float(h);
                cam_speed = std::clamp(pos_delta * 2.5f +
                                           (1.0f - std::clamp(fwd_dot, 0.0f, 1.0f)) * 25.0f,
                                       0.0f, 1.0f);
                hist_valid = true;
            }
        }
        prev_cam = cam;
        has_prev_frame = true;
    } else {
        // Safe fallback when camera snapshot isn't available yet: disable temporal history cleanly.
        res_ubo.cur_proj[0] = 1.0f;
        res_ubo.cur_proj[1] = 1.0f;
        res_ubo.cur_proj[2] = 1.0000333f;
        res_ubo.cur_proj[3] = -0.1f;
        has_prev_frame = false;
    }
    const u32 half_list_off = max_tile_count;
    const u32 active_list_off = max_tile_count * 2u;
    res_ubo.dims_flags[0] = trace_extent.width;
    res_ubo.dims_flags[1] = trace_extent.height;
    res_ubo.dims_flags[2] = tile_extent.width;
    res_ubo.dims_flags[3] = tile_extent.height;
    res_ubo.ctrl[0] = active_list_off;
    res_ubo.ctrl[1] = (ultra_mode ? 1u : 0u) | (temporal_on ? 2u : 0u) | (parity << 2u) |
                      (hist_valid ? 8u : 0u);
    std::memcpy(&res_ubo.ctrl[2], &cam_speed, sizeof(float));
    res_ubo.ctrl[3] = 0u;

    scheduler.EndRendering();

    // 1. Transition HDR target from ColorAttachment -> ShaderReadOnly for pre-VFX radiance SPD.
    if (!use_proxy) {
        runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }

    const vk::Image hiz_img = vk::Image(hiz_pyramid);
    const vk::Image rad_img = vk::Image(rad_pyramid);
    const vk::Image rtr_img = vk::Image(raw_trace_img);
    const vk::Image rht_img = vk::Image(raw_hit_img);
    const vk::Image hist_cur_img = vk::Image(history_img[cur_slot]);
    const vk::Image hist_prv_img = vk::Image(history_img[prev_slot]);
    const vk::Image meta_cur_img = vk::Image(meta_img[cur_slot]);
    const vk::Image meta_prv_img = vk::Image(meta_img[prev_slot]);
    const vk::Image tmask_cur_img = vk::Image(tile_mask_img[cur_slot]);
    const vk::Image tmask_prv_img = vk::Image(tile_mask_img[prev_slot]);

    const vk::ImageView hiz_all_v = *hiz_full_view;
    const vk::ImageView rad_all_v = *rad_full_view;
    const vk::ImageView rad_m0_v = *rad_mip_views[0];
    const vk::ImageView rtr_v = *raw_trace_view;
    const vk::ImageView rht_v = *raw_hit_view;
    const vk::ImageView hist_cur_v = *history_view[cur_slot];
    const vk::ImageView hist_prv_v = *history_view[prev_slot];
    const vk::ImageView meta_cur_v = *meta_view[cur_slot];
    const vk::ImageView meta_prv_v = *meta_view[prev_slot];
    const vk::ImageView tmask_cur_v = *tile_mask_view[cur_slot];
    const vk::ImageView tmask_prv_v = *tile_mask_view[prev_slot];
    const vk::Sampler samp = *trilinear_sampler;
    const vk::Buffer ind_b = indirect_buf;
    const vk::Buffer tlist_b = tile_list_buf;
    const vk::Buffer ubo_b = resolve_ubo_buf;
    const u32 mips = allocated_mips;
    const vk::Extent2D tr_ext = trace_extent;
    const vk::Extent2D tl_ext = tile_extent;
    const u32 num_tiles = max_tile_count;
    const bool need_prime = !targets_primed;
    targets_primed = true;

    std::array<vk::ImageView, kPyramidMips> hiz_mv{};
    std::array<vk::ImageView, kPyramidMips> rad_mv{};
    for (u32 m = 0u; m < kPyramidMips; ++m) {
        hiz_mv[m] = *hiz_mip_views[m];
        rad_mv[m] = *rad_mip_views[m];
    }
    const auto hiz_ext = hiz_mip_extents;
    const auto rad_ext = rad_mip_extents;
    const vk::Pipeline hiz_p = *hiz_pipeline;
    const vk::PipelineLayout hiz_l = *hiz_layout;
    const vk::Pipeline rad_p = *rad_pipeline;
    const vk::PipelineLayout rad_l = *rad_layout;
    const vk::Pipeline tr_full_p = *trace_full_pipeline;
    const vk::Pipeline tr_half_p = *trace_half_pipeline;
    const vk::PipelineLayout tr_l = *trace_layout;
    const vk::Pipeline res_p = ultra_mode ? *resolve_full_pipeline : *resolve_half_pipeline;
    const vk::PipelineLayout res_l = *resolve_layout;
    const vk::PipelineLayout comp_l = *comp_layout;

    // Passes 1 + 2: Hi-Z Depth Pyramid + Glossy Tile Classification + Pre-VFX Radiance SPD
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ssr_HiZAndMips);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A715510ULL, hiz_ext[0].width, hiz_ext[0].height, mips),
                   [hiz_ext, mips] {
                       return fmt::format(
                           "NativeSSR v2: HiZ+Classify + Radiance SPD {}x{} ({} mips) [VULKAN-NATIVE]",
                           hiz_ext[0].width, hiz_ext[0].height, mips);
                   });
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange all_mips{vk::ImageAspectFlagBits::eColor, 0u, mips, 0u, 1u};
        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};

        // Reset indirect dispatch counters ({0, 1, 1, 0} x 3) and upload Resolve UBO inline.
        const std::array<u32, 12> ind_init{0u, 1u, 1u, 0u, 0u, 1u, 1u, 0u, 0u, 1u, 1u, 0u};
        cmdbuf.updateBuffer(ind_b, 0u, sizeof(ind_init), ind_init.data());
        cmdbuf.updateBuffer(ubo_b, 0u, sizeof(res_ubo), &res_ubo);

        std::array<vk::BufferMemoryBarrier2, 2> buf_pre{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
             .buffer = ind_b,
             .offset = 0u,
             .size = 48u},
            {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eUniformRead,
             .buffer = ubo_b,
             .offset = 0u,
             .size = sizeof(res_ubo)},
        }};

        std::array<vk::ImageMemoryBarrier2, 10> pre{};
        u32 pre_n = 0u;
        if (use_proxy) {
            pre[pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = proxy_img,
                .subresourceRange = one_mip,
            };
        }
        if (need_prime) {
            // Prime prev-slot images from Undefined -> ShaderReadOnlyOptimal on frame 0 so
            // descriptors bound to prev-slot always satisfy Vulkan 1.3 layout validation.
            for (vk::Image img : {hist_prv_img, meta_prv_img, tmask_prv_img}) {
                pre[pre_n++] = {
                    .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                    .srcAccessMask = vk::AccessFlagBits2::eNone,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = img,
                    .subresourceRange = one_mip,
                };
            }
        }
        pre[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = hiz_img,
            .subresourceRange = all_mips,
        };
        pre[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = rad_img,
            .subresourceRange = all_mips,
        };
        pre[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = need_prime ? vk::ImageLayout::eUndefined
                                    : vk::ImageLayout::eShaderReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = tmask_cur_img,
            .subresourceRange = one_mip,
        };
        pre[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = rtr_img,
            .subresourceRange = one_mip,
        };
        pre[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = rht_img,
            .subresourceRange = one_mip,
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(buf_pre.size()),
            .pBufferMemoryBarriers = buf_pre.data(),
            .imageMemoryBarrierCount = pre_n,
            .pImageMemoryBarriers = pre.data(),
        });

        const u32 spd_gx = std::max((hiz_ext[0].width + 31u) / 32u, (tl_ext.width + 3u) / 4u);
        const u32 spd_gy = std::max((hiz_ext[0].height + 31u) / 32u, (tl_ext.height + 3u) / 4u);

        // Pass 1: Hi-Z Min-Z Depth Pyramid + 16x16 Glossy Tile Classifier
        {
            const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
            const vk::DescriptorImageInfo g_in{VK_NULL_HANDLE, in.gloss_view, in.gloss_layout};
            const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
            std::array<vk::DescriptorImageInfo, kPyramidMips> outs{};
            for (u32 m = 0u; m < kPyramidMips; ++m) {
                outs[m] = {VK_NULL_HANDLE, hiz_mv[m], vk::ImageLayout::eGeneral};
            }
            const vk::DescriptorImageInfo tmask_out{VK_NULL_HANDLE, tmask_cur_v, vk::ImageLayout::eGeneral};
            const vk::DescriptorBufferInfo ind_info{ind_b, 0u, 48u};
            const vk::DescriptorBufferInfo tlist_info{tlist_b, 0u, vk::DeviceSize(num_tiles) * 3u * sizeof(u32)};
            const std::array<vk::WriteDescriptorSet, 11> writes{{
                {.dstBinding = 0,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &d_in},
                {.dstBinding = 1,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &g_in},
                {.dstBinding = 2,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &samp_in},
                {.dstBinding = 3,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &outs[0]},
                {.dstBinding = 4,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &outs[1]},
                {.dstBinding = 5,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &outs[2]},
                {.dstBinding = 6,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &outs[3]},
                {.dstBinding = 7,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &outs[4]},
                {.dstBinding = 8,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &tmask_out},
                {.dstBinding = 9,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &ind_info},
                {.dstBinding = 10, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &tlist_info},
            }};
            const SsrHiZPush pc{
                hiz_ext[0].width, hiz_ext[0].height,
                hiz_ext[1].width, hiz_ext[1].height,
                hiz_ext[2].width, hiz_ext[2].height,
                hiz_ext[3].width, hiz_ext[3].height,
                hiz_ext[4].width, hiz_ext[4].height,
                tl_ext.width,     tl_ext.height,
                mips,
                ultra_mode ? 1u : 0u,
                half_list_off,
                active_list_off,
            };
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, hiz_p);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, hiz_l, 0, writes);
            cmdbuf.pushConstants(hiz_l, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
            cmdbuf.dispatch(spd_gx, spd_gy, 1u);
        }

        // Pass 2: Pre-VFX Glossy Radiance Pyramid (overlaps cleanly with Pass 1 on GPU).
        {
            const vk::DescriptorImageInfo hdr_in{VK_NULL_HANDLE, hdr_view,
                                                 vk::ImageLayout::eShaderReadOnlyOptimal};
            const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
            std::array<vk::DescriptorImageInfo, kPyramidMips> outs{};
            for (u32 m = 0u; m < kPyramidMips; ++m) {
                outs[m] = {VK_NULL_HANDLE, rad_mv[m], vk::ImageLayout::eGeneral};
            }
            const std::array<vk::WriteDescriptorSet, 7> writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &hdr_in},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,      .pImageInfo = &samp_in},
                {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[0]},
                {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[1]},
                {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[2]},
                {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[3]},
                {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[4]},
            }};
            const SsrRadPush pc{
                rad_ext[0].width, rad_ext[0].height,
                rad_ext[1].width, rad_ext[1].height,
                rad_ext[2].width, rad_ext[2].height,
                rad_ext[3].width, rad_ext[3].height,
                rad_ext[4].width, rad_ext[4].height,
                1.0f / float(rad_ext[0].width), 1.0f / float(rad_ext[0].height),
                mips, 0u,
            };
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, rad_p);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, rad_l, 0, writes);
            cmdbuf.pushConstants(rad_l, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
            cmdbuf.dispatch(spd_gx, spd_gy, 1u);
        }

        // Pyramids, tile masks, tile lists, and indirect dispatch args ready for Pass 3 & 4.
        const std::array<vk::BufferMemoryBarrier2, 2> buf_ready{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
             .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
             .buffer = ind_b,
             .offset = 0u,
             .size = 48u},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .buffer = tlist_b,
             .offset = 0u,
             .size = vk::DeviceSize(num_tiles) * 3u * sizeof(u32)},
        }};
        const std::array<vk::ImageMemoryBarrier2, 3> pyr_ready{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = hiz_img,
             .subresourceRange = all_mips},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                             vk::PipelineStageFlagBits2::eFragmentShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = rad_img,
             .subresourceRange = all_mips},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                             vk::PipelineStageFlagBits2::eFragmentShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = tmask_cur_img,
             .subresourceRange = one_mip},
        }};
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(buf_ready.size()),
            .pBufferMemoryBarriers = buf_ready.data(),
            .imageMemoryBarrierCount = u32(pyr_ready.size()),
            .pImageMemoryBarriers = pyr_ready.data(),
        });
    });

    // Pass 3: Indirect Tile-Culled Hi-Z DDA + GGX VNDF Checkerboard Raymarch
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ssr_Raymarch);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A715511ULL, tr_ext.width, tr_ext.height,
                                         ultra_mode ? 1u : 0u),
                   [tr_ext, ultra_mode] {
                       return fmt::format(
                           "NativeSSR v2: Indirect DDA+GGX Trace {}x{} ({}) [VULKAN-NATIVE]",
                           tr_ext.width, tr_ext.height, ultra_mode ? "Ultra" : "Standard");
                   });
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
        const vk::DescriptorImageInfo hiz_in{VK_NULL_HANDLE, hiz_all_v,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rad_in{VK_NULL_HANDLE, rad_all_v,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gl_in{VK_NULL_HANDLE, in.gloss_view, in.gloss_layout};
        const vk::DescriptorImageInfo nrm_in{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo rtr_out{VK_NULL_HANDLE, rtr_v, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rht_out{VK_NULL_HANDLE, rht_v, vk::ImageLayout::eGeneral};
        const vk::DescriptorBufferInfo tlist_info{tlist_b, 0u, vk::DeviceSize(num_tiles) * 3u * sizeof(u32)};
        const std::array<vk::WriteDescriptorSet, 10> writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &d_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &hiz_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &rad_in},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &gl_in},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &nrm_in},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &samp_in},
            {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &rtr_out},
            {.dstBinding = 7, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &rht_out},
            {.dstBinding = 8, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo1_info},
            {.dstBinding = 9, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &tlist_info},
        }};
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, tr_l, 0, writes);

        const u32 trace_flags =
            (ultra_mode ? 1u : 0u) | (ggx_on ? 2u : 0u) | (parity << 2u);
        const u32 max_mip = mips > 0u ? (mips - 1u) : 0u;

        // 3A: Mirror / glossy tiles (Full-Res 2x1 Checkerboard, Ultra mode only).
        if (ultra_mode) {
            const SsrTracePush pc_full{
                tr_ext.width, tr_ext.height, w, h, in.d0_dword_offset, trace_flags,
                max_mip, max_mip, 0u, f_idx,
            };
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, tr_full_p);
            cmdbuf.pushConstants(tr_l, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc_full), &pc_full);
            cmdbuf.dispatchIndirect(ind_b, 0u);
        }

        // 3B: Semi-rough tiles (Ultra) or all active tiles (Standard) — Half-Res 2x1 Checkerboard.
        {
            const SsrTracePush pc_half{
                tr_ext.width, tr_ext.height, w, h, in.d0_dword_offset, trace_flags,
                max_mip, max_mip, half_list_off, f_idx,
            };
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, tr_half_p);
            cmdbuf.pushConstants(tr_l, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc_half), &pc_half);
            cmdbuf.dispatchIndirect(ind_b, 16u);
        }

        // Transition raw trace + hit outputs to ShaderReadOnlyOptimal, and curr history/meta to General.
        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const std::array<vk::ImageMemoryBarrier2, 4> post_trace{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = rtr_img,
             .subresourceRange = one_mip},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = rht_img,
             .subresourceRange = one_mip},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                             vk::PipelineStageFlagBits2::eFragmentShader,
             .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .oldLayout = need_prime ? vk::ImageLayout::eUndefined
                                     : vk::ImageLayout::eShaderReadOnlyOptimal,
             .newLayout = vk::ImageLayout::eGeneral,
             .image = hist_cur_img,
             .subresourceRange = one_mip},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .oldLayout = need_prime ? vk::ImageLayout::eUndefined
                                     : vk::ImageLayout::eShaderReadOnlyOptimal,
             .newLayout = vk::ImageLayout::eGeneral,
             .image = meta_cur_img,
             .subresourceRange = one_mip},
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(post_trace.size()),
            .pImageMemoryBarriers = post_trace.data(),
        });
    });

    // Pass 4: Indirect Active-Tile Spatiotemporal Resolve & Variance Filter
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A715512ULL, tr_ext.width, tr_ext.height,
                                         ultra_mode ? 1u : 0u),
                   [tr_ext, ultra_mode] {
                       return fmt::format(
                           "NativeSSR v2: Temporal Resolve+Composite {}x{} ({}) [VULKAN-NATIVE]",
                           tr_ext.width, tr_ext.height, ultra_mode ? "Ultra" : "Standard");
                   });
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::DescriptorImageInfo rtr_in{VK_NULL_HANDLE, rtr_v, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rht_in{VK_NULL_HANDLE, rht_v, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo hprv_in{VK_NULL_HANDLE, hist_prv_v, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo mprv_in{VK_NULL_HANDLE, meta_prv_v, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo tmcur_in{VK_NULL_HANDLE, tmask_cur_v, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo tmprv_in{VK_NULL_HANDLE, tmask_prv_v, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
        const vk::DescriptorImageInfo gl_in{VK_NULL_HANDLE, in.gloss_view, in.gloss_layout};
        const vk::DescriptorImageInfo nrm_in{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo hcur_out{VK_NULL_HANDLE, hist_cur_v, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mcur_out{VK_NULL_HANDLE, meta_cur_v, vk::ImageLayout::eGeneral};
        const vk::DescriptorBufferInfo tlist_info{tlist_b, 0u, vk::DeviceSize(num_tiles) * 3u * sizeof(u32)};
        const vk::DescriptorBufferInfo ubo_info{ubo_b, 0u, sizeof(SsrResolveUbo)};
        const std::array<vk::WriteDescriptorSet, 14> writes{{
            {.dstBinding = 0,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &rtr_in},
            {.dstBinding = 1,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &rht_in},
            {.dstBinding = 2,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &hprv_in},
            {.dstBinding = 3,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &mprv_in},
            {.dstBinding = 4,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &tmcur_in},
            {.dstBinding = 5,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &tmprv_in},
            {.dstBinding = 6,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &d_in},
            {.dstBinding = 7,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &gl_in},
            {.dstBinding = 8,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &nrm_in},
            {.dstBinding = 9,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &samp_in},
            {.dstBinding = 10, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &hcur_out},
            {.dstBinding = 11, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &mcur_out},
            {.dstBinding = 12, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &tlist_info},
            {.dstBinding = 13, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, res_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, res_l, 0, writes);
        cmdbuf.dispatchIndirect(ind_b, 32u);

        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const std::array<vk::ImageMemoryBarrier2, 2> res_ready{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                             vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = hist_cur_img,
             .subresourceRange = one_mip},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = meta_cur_img,
             .subresourceRange = one_mip},
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(res_ready.size()),
            .pImageMemoryBarriers = res_ready.data(),
        });
    });

    // Transition HDR target back to ColorAttachmentOptimal for Pass 5 additive PBR composite.
    if (!use_proxy) {
        runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                        vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        vk::AccessFlagBits2::eColorAttachmentRead |
                            vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime.FlushBarriers();
    }

    // Pass 5: Tile-Masked Energy-Conserving PBR Composite
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (use_proxy) {
            const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageMemoryBarrier2 hdr_back{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = one_mip,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &hdr_back});
        }

        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo ri{
            .renderArea = {{0, 0}, {w, h}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        };
        cmdbuf.beginRendering(ri);
        cmdbuf.setViewport(0, vk::Viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f});
        cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, {w, h}});

        const vk::DescriptorImageInfo tr_in{VK_NULL_HANDLE, hist_cur_v,
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
        const vk::DescriptorImageInfo gl_in{VK_NULL_HANDLE, in.gloss_view, in.gloss_layout};
        const vk::DescriptorImageInfo nrm_in{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
        const vk::DescriptorImageInfo spc_in{VK_NULL_HANDLE, in.spec_view, in.spec_layout};
        const vk::DescriptorImageInfo ao_in{VK_NULL_HANDLE, in.ao_view, in.ao_layout};
        const vk::DescriptorImageInfo env_in{VK_NULL_HANDLE, in.env_view, in.env_layout};
        const vk::DescriptorImageInfo rad0_in{VK_NULL_HANDLE, rad_m0_v,
                                              vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo tmcur_in{VK_NULL_HANDLE, tmask_cur_v,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const std::array<vk::WriteDescriptorSet, 12> writes{{
            {.dstBinding = 0,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &tr_in},
            {.dstBinding = 1,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &d_in},
            {.dstBinding = 2,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &gl_in},
            {.dstBinding = 3,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &nrm_in},
            {.dstBinding = 4,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &spc_in},
            {.dstBinding = 5,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &ao_in},
            {.dstBinding = 6,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &env_in},
            {.dstBinding = 7,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &rad0_in},
            {.dstBinding = 8,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &samp_in},
            {.dstBinding = 9,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo1_info},
            {.dstBinding = 10, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo2_info},
            {.dstBinding = 11, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &tmcur_in},
        }};
        const SsrCompPush pc{
            in.d0_dword_offset,
            in.d1_dword_offset,
            (ultra_mode ? 1u : 0u) | (spec_ao_on ? 2u : 0u),
            (tl_ext.width & 0xFFFFu) | ((tl_ext.height & 0xFFFFu) << 16u),
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, comp_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, comp_l, 0, writes);
        cmdbuf.pushConstants(comp_l, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
    });

    scheduler.BumpDescriptorStateEpoch();
    scheduler.BumpPushConstantsEpoch();
    // Binding `comp_pipe` (only Viewport/Scissor dynamic) disturbs all other graphics dynamic
    // states (depth/stencil/cull/blend/colorWriteMask) per Vulkan 1.3 spec Section 10.1.
    scheduler.GetDynamicState().Invalidate();
}

} // namespace Vulkan

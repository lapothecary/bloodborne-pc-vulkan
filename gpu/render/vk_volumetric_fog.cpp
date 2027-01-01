// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 (v1.3.9-beta): Native Volumetric Froxel Fog (Vulkan 1.2/1.3 Compute, All GPUs).
#include "render/vk_volumetric_fog.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fmt/format.h>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/volumetric_fog_apply_frag.h"
#include "bbgpu/shaders/volumetric_fog_inject_comp.h"
#include "bbgpu/shaders/volumetric_fog_integrate_comp.h"
#include "bbgpu/shaders/volumetric_fog_resolve_comp.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_cheats.h"
#include "shim/bbport_settings.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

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

float HalfToFloat(u16 h) noexcept {
    const u32 sign = static_cast<u32>(h & 0x8000u) << 16u;
    const u32 exp = (h >> 10u) & 0x1Fu;
    const u32 mant = h & 0x03FFu;
    u32 bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            u32 m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (static_cast<u32>(e + 127) << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(float));
    return f;
}

} // namespace

VkVolumetricFog::VkVolumetricFog(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                                 PipelineCache* pipeline_cache)
    : instance_{instance}, scheduler_{scheduler}, runtime_{runtime},
      pipeline_cache_{pipeline_cache} {}

VkVolumetricFog::~VkVolumetricFog() {
    ReleaseTargets(true);
}

void VkVolumetricFog::DestroyBuffers() {
    const VmaAllocator allocator = instance_.GetAllocator();
    if (ubo_buf_ != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, ubo_buf_, ubo_alloc_);
        ubo_buf_ = VK_NULL_HANDLE;
        ubo_alloc_ = VK_NULL_HANDLE;
    }
    if (dummy_ssbo_buf_ != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, dummy_ssbo_buf_, dummy_ssbo_alloc_);
        dummy_ssbo_buf_ = VK_NULL_HANDLE;
        dummy_ssbo_alloc_ = VK_NULL_HANDLE;
    }
    if (scene_state_buf_ != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, scene_state_buf_, scene_state_alloc_);
        scene_state_buf_ = VK_NULL_HANDLE;
        scene_state_alloc_ = VK_NULL_HANDLE;
    }
}

void VkVolumetricFog::ReleaseTargets(bool finish_scheduler) {
    if (!targets_allocated_ && ubo_buf_ == VK_NULL_HANDLE && dummy_ssbo_buf_ == VK_NULL_HANDLE &&
        scene_state_buf_ == VK_NULL_HANDLE && !integrated_view_ && !scatter_view_[0] &&
        !dummy_2d_view_ && !dummy_depth_view_) {
        return;
    }
    if (finish_scheduler) {
        scheduler_.Finish();
    }
    for (u32 i = 0u; i < 2u; ++i) {
        scatter_view_[i].reset();
        scatter_vol_[i] = VideoCore::HostImage{};
    }
    integrated_view_.reset();
    integrated_vol_ = VideoCore::HostImage{};
    dummy_2d_view_.reset();
    dummy_2d_img_ = VideoCore::HostImage{};
    dummy_depth_view_.reset();
    dummy_depth_img_ = VideoCore::HostImage{};
    DestroyBuffers();
    targets_allocated_ = false;
    targets_primed_ = false;
    has_prev_frame_ = false;
    pending_apply_ = false;
    ping_pong_ = 0u;
    last_mode_ = 0;
}

void VkVolumetricFog::ReleaseDisabledTargets() {
    if (BbSettings::EffectiveVolumetricFogMode() != 0) {
        return;
    }
    ReleaseTargets(true);
}

bool VkVolumetricFog::EnsureInit() {
    if (initialized_) {
        return true;
    }
    if (init_failed_) {
        return false;
    }
    const vk::Device device = instance_.GetDevice();
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};

    linear_clamp_sampler_ = Check<"create volfog linear sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));

    point_clamp_sampler_ = Check<"create volfog point sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));

    shadow_cmp_sampler_ = Check<"create volfog shadow compare sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .compareEnable = VK_TRUE,
        .compareOp = vk::CompareOp::eLessOrEqual,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));

    // Pass 0: Scene Atmosphere LightSet Resolve (`volumetric_fog_resolve.comp`)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 7> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eUniformBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3, .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        resolve_ds_layout_ = Check<"create volfog resolve ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::DescriptorSetLayout dsl = *resolve_ds_layout_;
        resolve_pipe_layout_ = Check<"create volfog resolve pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule mod = CompileSPV(VOLUMETRIC_FOG_RESOLVE_COMP, device);
        resolve_pipeline_ = Check<"create volfog resolve pipeline">(device.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                    .module = mod,
                                    .pName = "main"},
                          .layout = *resolve_pipe_layout_,
                      }));
        device.destroyShaderModule(mod);
    }

    // Pass 1: Media Injection & Temporal Reprojection (`volumetric_fog_inject.comp`)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 14> bindings{{
            {.binding = 0,  .descriptorType = vk::DescriptorType::eUniformBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,  .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,  .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,  .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6,  .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 7,  .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 8,  .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 9,  .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 10, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 11, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 12, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 13, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        inject_ds_layout_ = Check<"create volfog inject ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::DescriptorSetLayout dsl = *inject_ds_layout_;
        inject_pipe_layout_ = Check<"create volfog inject pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule mod = CompileSPV(VOLUMETRIC_FOG_INJECT_COMP, device);
        inject_pipeline_ = Check<"create volfog inject pipeline">(device.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                    .module = mod,
                                    .pName = "main"},
                          .layout = *inject_pipe_layout_,
                      }));
        device.destroyShaderModule(mod);
    }

    // Pass 2: Front-to-Back Exponential Integration (`volumetric_fog_integrate.comp`)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eUniformBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2, .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        integrate_ds_layout_ = Check<"create volfog integrate ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::DescriptorSetLayout dsl = *integrate_ds_layout_;
        integrate_pipe_layout_ = Check<"create volfog integrate pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule mod = CompileSPV(VOLUMETRIC_FOG_INTEGRATE_COMP, device);
        integrate_pipeline_ = Check<"create volfog integrate pipeline">(device.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                    .module = mod,
                                    .pName = "main"},
                          .layout = *integrate_pipe_layout_,
                      }));
        device.destroyShaderModule(mod);
    }

    // Pass 3: HDR Scene Composite (`FULLSCREEN_VERT` + `volumetric_fog_apply.frag`)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 2, .descriptorType = vk::DescriptorType::eSampler,      .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 3, .descriptorType = vk::DescriptorType::eSampler,      .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};
        apply_ds_layout_ = Check<"create volfog apply ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(VolFogApplyPushConstants),
        };
        const vk::DescriptorSetLayout dsl = *apply_ds_layout_;
        apply_pipe_layout_ = Check<"create volfog apply pipe layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        apply_vs_ = vk::UniqueShaderModule(CompileSPV(FULLSCREEN_VERT, device), device);
        apply_fs_ = vk::UniqueShaderModule(CompileSPV(VOLUMETRIC_FOG_APPLY_FRAG, device), device);
    }

    initialized_ = true;
    return true;
}

bool VkVolumetricFog::EnsureTargets() {
    if (targets_allocated_ && integrated_view_ && scatter_view_[0] && scatter_view_[1] &&
        dummy_2d_view_ && dummy_depth_view_ && ubo_buf_ != VK_NULL_HANDLE &&
        dummy_ssbo_buf_ != VK_NULL_HANDLE && scene_state_buf_ != VK_NULL_HANDLE) {
        return true;
    }

    const vk::Device device = instance_.GetDevice();
    const VmaAllocator allocator = instance_.GetAllocator();
    profile_ = ComputeVolumetricFogGridProfile(instance_.IsTightVramDevice());

    auto create_3d = [&](VideoCore::HostImage& img, vk::UniqueImageView& view) {
        img = VideoCore::HostImage(device, allocator);
        img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e3D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .extent = {profile_.width, profile_.height, profile_.depth},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check<"create volfog 3d view">(device.createImageViewUnique({
            .image = vk::Image(img),
            .viewType = vk::ImageViewType::e3D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        }));
    };

    for (u32 i = 0u; i < 2u; ++i) {
        create_3d(scatter_vol_[i], scatter_view_[i]);
    }
    create_3d(integrated_vol_, integrated_view_);

    dummy_2d_img_ = VideoCore::HostImage(device, allocator);
    dummy_2d_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    dummy_2d_view_ = Check<"create volfog dummy 2d view">(device.createImageViewUnique({
        .image = vk::Image(dummy_2d_img_),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));

    dummy_depth_img_ = VideoCore::HostImage(device, allocator);
    dummy_depth_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eD32Sfloat,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eDepthStencilAttachment,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    dummy_depth_view_ = Check<"create volfog dummy depth view">(device.createImageViewUnique({
        .image = vk::Image(dummy_depth_img_),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eD32Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u},
    }));

    if (!CreateDeviceBuffer(allocator, sizeof(VolFogUbo),
                            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            ubo_buf_, ubo_alloc_) ||
        !CreateDeviceBuffer(allocator, 256u,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            dummy_ssbo_buf_, dummy_ssbo_alloc_) ||
        !CreateDeviceBuffer(allocator, sizeof(VolFogSceneState),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            scene_state_buf_, scene_state_alloc_)) {
        ReleaseTargets(false);
        return false;
    }

    targets_allocated_ = true;
    targets_primed_ = false;
    has_prev_frame_ = false;
    ping_pong_ = 0u;
    return true;
}

vk::Pipeline VkVolumetricFog::GetOrCreateApplyPipeline(vk::Format color_format) {
    if (const auto it = apply_pipelines_.find(color_format); it != apply_pipelines_.end()) {
        return *it->second;
    }
    const vk::Device device = instance_.GetDevice();
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};

    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex,   .module = *apply_vs_, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment, .module = *apply_fs_, .pName = "main"},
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
    // Premultiplied transmittance blend: dst_rgb = src_rgb (inscatter) + dst_rgb * src_a (T);
    // dst_a stays untouched.
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = vk::BlendFactor::eOne,
        .dstColorBlendFactor = vk::BlendFactor::eSrcAlpha,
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
    const vk::GraphicsPipelineCreateInfo pci{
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
        .layout = *apply_pipe_layout_,
    };
    auto pipe = Check<"create volfog apply pipeline">(device.createGraphicsPipelineUnique(vk_cache, pci));
    const vk::Pipeline handle = *pipe;
    apply_pipelines_.emplace(color_format, std::move(pipe));
    return handle;
}

bool VkVolumetricFog::Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                              const VolFogFrameInputs& in, int mode,
                              const CameraMotion::SsrCameraSnapshot& cam, vk::Image proxy_img,
                              u32 proxy_w, u32 proxy_h, bool defer_apply) {
    pending_apply_ = false;
    const float intensity_scale = BbSettings::EffectiveVolumetricFogIntensity();
    if (mode <= 0 || !cam.valid || intensity_scale <= 0.0f) {
        return false;
    }
    if (BbSettings::Get().dbg_bisect_skip_volumetric_fog.load(std::memory_order_relaxed)) [[unlikely]] {
        return false;
    }
    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 64u && proxy_h >= 64u);
    const u32 w = use_proxy ? proxy_w : hdr_image.info.size.width;
    const u32 h = use_proxy ? proxy_h : hdr_image.info.size.height;
    if (w < 64u || h < 64u || !hdr_view || !in.depth_view) {
        return false;
    }
    if (!EnsureInit() || !EnsureTargets()) {
        return false;
    }
    const vk::Pipeline apply_pipe = GetOrCreateApplyPipeline(hdr_image.info.pixel_format);
    if (!apply_pipe) {
        return false;
    }

    const u32 f_idx = frame_counter_++;
    const u32 cur_slot = ping_pong_ & 1u;
    const u32 prev_slot = cur_slot ^ 1u;
    ping_pong_ ^= 1u;

    const bool mode_changed = (last_mode_ != mode);
    last_mode_ = mode;

    const VolumetricFogDepthParams dp = ComputeVolFogDepthParams();
    const VolFogArtTuning art = ComputeVolFogArtTuning(mode, intensity_scale);

    VolFogUbo ubo{};
    std::memcpy(ubo.inv_view, cam.inv_view.data(), sizeof(ubo.inv_view));
    std::memcpy(ubo.cur_proj, cam.proj.data(), sizeof(ubo.cur_proj));
    ubo.grid_depth[0] = dp.near_z;
    ubo.grid_depth[1] = dp.far_z;
    ubo.grid_depth[2] = dp.log_ratio;
    ubo.grid_depth[3] = dp.inv_log_ratio;

    const float cl_inv_log =
        (in.cluster_depth.log_far_over_near > 1e-6f)
            ? (1.0f / in.cluster_depth.log_far_over_near)
            : 0.0f;
    ubo.cluster_depth[0] = in.cluster_depth.z_near;
    ubo.cluster_depth[1] = cl_inv_log;
    ubo.cluster_depth[2] = static_cast<float>(kClusterTilesX);
    ubo.cluster_depth[3] = static_cast<float>(kClusterTilesY);

    ubo.art_params[0] = art.sigma_base;
    ubo.art_params[1] = art.dir_gain;
    ubo.art_params[2] = art.local_gain;
    ubo.art_params[3] = art.mie_g;
    ubo.art_params2[0] = art.ambient_gain;
    ubo.art_params2[1] = art.height_strength;
    ubo.art_params2[2] = art.temporal_blend;
    ubo.art_params2[3] = 0.0f;

    ubo.grid_dims[0] = profile_.width;
    ubo.grid_dims[1] = profile_.height;
    ubo.grid_dims[2] = profile_.depth;
    ubo.grid_dims[3] = f_idx;

    ubo.offsets0[0] = in.csm.b0_dword_offset;
    ubo.offsets0[1] = in.csm.b1_dword_offset;
    ubo.offsets0[2] = in.dir.d0_dword_offset;
    ubo.offsets0[3] = in.fog_d0_dword_offset;

    const bool has_csm = in.csm.valid && in.csm.csm_atlas_view &&
                         in.csm.ssbo1_info.buffer && in.csm.ssbo2_info.buffer;
    const bool has_dir = in.dir.valid && in.dir.ssbo1_info.buffer;
    const bool has_fog_cb = in.fog_cb_valid && in.fog_ssbo1_info.buffer;
    const bool has_clustered = in.clustered_valid && in.cluster_light_count > 0u &&
                               in.cluster_lights_buf && in.cluster_grid_buf &&
                               in.cluster_indices_buf;
    const bool has_g0 = bool(in.g0_view);

    ubo.cluster_ctrl[0] = has_clustered ? in.cluster_light_count : 0u;
    ubo.cluster_ctrl[1] = (has_clustered && in.cluster_spot_proj_buf) ? in.cluster_spot_count : 0u;
    ubo.cluster_ctrl[2] = kClusterSlicesZ;
    ubo.cluster_ctrl[3] = (has_csm && in.csm.csm_dyn_view) ? (in.csm.csm_dyn_mask & 0x0Cu) : 0u;

    bool hist_valid = false;
    float cam_speed = 0.0f;
    if (!mode_changed && has_prev_frame_ && prev_cam_.valid && targets_primed_) {
        const float dx = cam.inv_view[3] - prev_cam_.inv_view[3];
        const float dy = cam.inv_view[7] - prev_cam_.inv_view[7];
        const float dz = cam.inv_view[11] - prev_cam_.inv_view[11];
        const float pos_delta = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float fwd_dot = cam.inv_view[2] * prev_cam_.inv_view[2] +
                              cam.inv_view[6] * prev_cam_.inv_view[6] +
                              cam.inv_view[10] * prev_cam_.inv_view[10];
        const float proj_diff = std::max(std::abs(cam.proj[0] - prev_cam_.proj[0]),
                                         std::abs(cam.proj[1] - prev_cam_.proj[1]));
        if (std::isfinite(pos_delta) && std::isfinite(fwd_dot) && pos_delta < 4.0f &&
            fwd_dot > 0.70f && proj_diff < 0.25f) {
            MultiplyAffine3x4(prev_cam_.view, cam.inv_view, ubo.reproject);
            std::memcpy(ubo.prev_proj, prev_cam_.proj.data(), sizeof(ubo.prev_proj));
            cam_speed = std::clamp(pos_delta * 2.0f +
                                       (1.0f - std::clamp(fwd_dot, 0.0f, 1.0f)) * 20.0f,
                                   0.0f, 1.0f);
            hist_valid = true;
        }
    }
    prev_cam_ = cam;
    has_prev_frame_ = true;
    ubo.art_params2[3] = cam_speed;

    u32 flags_bits = 0u;
    if (hist_valid) flags_bits |= kVolFogFlagHistValid;
    if (has_csm) flags_bits |= kVolFogFlagHasCsm;
    if (has_dir) flags_bits |= kVolFogFlagHasDirLight;
    if (has_fog_cb) flags_bits |= kVolFogFlagHasFogCb;
    if (has_clustered) flags_bits |= kVolFogFlagHasClustered;
    if (in.cluster_z_neg_fwd) flags_bits |= kVolFogFlagClusterZNegFwd;
    if (has_g0) flags_bits |= kVolFogFlagHasG0Lset;
    ubo.flags[0] = flags_bits;
    ubo.flags[1] = static_cast<u32>(mode);

    // Subtle 3D world-space low-mist drift clock (frozen cleanly during World Freeze A/B).
    const u64 now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (wind_start_ns_ == 0u) {
        wind_start_ns_ = now_ns;
    }
    u64 effective_ns = now_ns;
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        if (wind_freeze_start_ns_ == 0u) {
            wind_freeze_start_ns_ = now_ns;
        }
        effective_ns = wind_freeze_start_ns_;
    } else if (wind_freeze_start_ns_ != 0u) {
        if (now_ns > wind_freeze_start_ns_) {
            wind_start_ns_ += (now_ns - wind_freeze_start_ns_);
        }
        wind_freeze_start_ns_ = 0u;
    }
    const float wind_sec = static_cast<float>(
        std::fmod(static_cast<double>(effective_ns > wind_start_ns_ ? (effective_ns - wind_start_ns_) : 0u) *
                      1e-9,
                  10000.0));
    std::memcpy(&ubo.flags[2], &wind_sec, sizeof(float));

    scheduler_.EndRendering();

    // Ensure non-proxy HDR image is tracked in ColorAttachmentOptimal only when Pass 3 runs inline.
    if (!defer_apply && !use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                         vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime_.FlushBarriers();
    }

    const bool need_prime = !targets_primed_;
    targets_primed_ = true;

    const vk::Image sc_cur_img = vk::Image(scatter_vol_[cur_slot]);
    const vk::Image sc_prv_img = vk::Image(scatter_vol_[prev_slot]);
    const vk::Image int_img = vk::Image(integrated_vol_);
    const vk::Image d2d_img = vk::Image(dummy_2d_img_);
    const vk::Image ddp_img = vk::Image(dummy_depth_img_);
    const vk::Image hdr_img_h = use_proxy ? proxy_img : hdr_image.GetImage();

    const vk::ImageView sc_cur_v = *scatter_view_[cur_slot];
    const vk::ImageView sc_prv_v = *scatter_view_[prev_slot];
    const vk::ImageView int_v = *integrated_view_;
    const vk::ImageView d2d_v = *dummy_2d_view_;
    const vk::ImageView ddp_v = *dummy_depth_view_;

    const vk::Sampler lin_samp = *linear_clamp_sampler_;
    const vk::Sampler pt_samp = *point_clamp_sampler_;
    const vk::Sampler sh_samp = *shadow_cmp_sampler_;

    const vk::Buffer ubo_b = ubo_buf_;
    const vk::Buffer dummy_sb = dummy_ssbo_buf_;
    const vk::Buffer scene_state_b = scene_state_buf_;

    const vk::DescriptorImageInfo csm_img_info =
        has_csm ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.csm.csm_atlas_view,
                                          in.csm.csm_atlas_layout}
                : vk::DescriptorImageInfo{VK_NULL_HANDLE, ddp_v,
                                          vk::ImageLayout::eDepthStencilReadOnlyOptimal};
    const vk::DescriptorImageInfo csm_dyn_info =
        (has_csm && in.csm.csm_dyn_view && (in.csm.csm_dyn_mask & 0x0Cu) != 0u)
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.csm.csm_dyn_view,
                                      vk::ImageLayout::eShaderReadOnlyOptimal}
            : csm_img_info;
    const vk::DescriptorImageInfo g0_img_info =
        has_g0 ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.g0_view, in.g0_layout}
               : vk::DescriptorImageInfo{VK_NULL_HANDLE, d2d_v,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo depth_img_info{VK_NULL_HANDLE, in.depth_view, in.depth_layout};

    const vk::DescriptorBufferInfo dummy_buf_info{dummy_sb, 0u, 256u};
    const vk::DescriptorBufferInfo scene_state_info{scene_state_b, 0u, sizeof(VolFogSceneState)};
    const vk::DescriptorBufferInfo csm_s1_info = has_csm ? in.csm.ssbo1_info : dummy_buf_info;
    const vk::DescriptorBufferInfo csm_s2_info = has_csm ? in.csm.ssbo2_info : dummy_buf_info;
    const vk::DescriptorBufferInfo dir_s1_info = has_dir ? in.dir.ssbo1_info : dummy_buf_info;
    const vk::DescriptorBufferInfo fog_s1_info = has_fog_cb ? in.fog_ssbo1_info : dummy_buf_info;
    const vk::DescriptorBufferInfo cl_lights_info =
        has_clustered ? vk::DescriptorBufferInfo{in.cluster_lights_buf, 0u, VK_WHOLE_SIZE}
                      : dummy_buf_info;
    const vk::DescriptorBufferInfo cl_grid_info =
        has_clustered ? vk::DescriptorBufferInfo{in.cluster_grid_buf, 0u, VK_WHOLE_SIZE}
                      : dummy_buf_info;
    const vk::DescriptorBufferInfo cl_indices_info =
        has_clustered ? vk::DescriptorBufferInfo{in.cluster_indices_buf, 0u, VK_WHOLE_SIZE}
                      : dummy_buf_info;
    const vk::DescriptorBufferInfo cl_spots_info =
        (has_clustered && in.cluster_spot_proj_buf)
            ? vk::DescriptorBufferInfo{in.cluster_spot_proj_buf, 0u, VK_WHOLE_SIZE}
            : dummy_buf_info;

    const u32 gw = profile_.width;
    const u32 gh = profile_.height;
    const u32 gd = profile_.depth;
    const u32 gx = (gw + 7u) / 8u;
    const u32 gy = (gh + 7u) / 8u;

    const vk::Pipeline res_p = *resolve_pipeline_;
    const vk::PipelineLayout res_l = *resolve_pipe_layout_;
    const vk::Pipeline inj_p = *inject_pipeline_;
    const vk::PipelineLayout inj_l = *inject_pipe_layout_;
    const vk::Pipeline int_p = *integrate_pipeline_;
    const vk::PipelineLayout int_l = *integrate_pipe_layout_;
    const vk::PipelineLayout app_l = *apply_pipe_layout_;

    // Continuous across distant geometry <-> sky (1.0/1.0): zero pillar/spire cutout seam.
    const VolFogApplyPushConstants apply_pc{
        .proj_z_scale = cam.proj[2],
        .proj_z_offset = cam.proj[3],
        .near_z = dp.near_z,
        .far_z = dp.far_z,
        .inv_log_ratio = dp.inv_log_ratio,
        .sky_inscatter_scale = 1.0f,
        .sky_transmittance_weight = 1.0f,
        .flags = static_cast<u32>(mode),
    };

    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_VolFog);

    // Pass 0 + Pass 1: VolumetricFog:Resolve + VolumetricFog:Inject
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A73F001ULL, gw, gh, gd), [gw, gh, gd] {
            return fmt::format("VolumetricFog:Inject {}x{}x{} [VULKAN-NATIVE]", gw, gh, gd);
        });
    }
    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange color_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageSubresourceRange depth_rng{vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u};

        // Ensure prior in-flight compute reads / transfer writes on ubo_b complete before update.
        const vk::BufferMemoryBarrier2 ubo_war{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eUniformRead |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = ubo_b,
            .offset = 0u,
            .size = sizeof(ubo),
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &ubo_war,
        });
        cmdbuf.updateBuffer(ubo_b, 0u, sizeof(ubo), &ubo);

        std::array<vk::BufferMemoryBarrier2, 3> buf_pre{};
        u32 buf_pre_n = 0u;
        buf_pre[buf_pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eUniformRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = ubo_b,
            .offset = 0u,
            .size = sizeof(ubo),
        };

        if (need_prime) {
            cmdbuf.fillBuffer(dummy_sb, 0u, 256u, 0u);
            cmdbuf.fillBuffer(scene_state_b, 0u, sizeof(VolFogSceneState), 0u);
            buf_pre[buf_pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = dummy_sb,
                .offset = 0u,
                .size = 256u,
            };
            buf_pre[buf_pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderStorageWrite,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = scene_state_b,
                .offset = 0u,
                .size = sizeof(VolFogSceneState),
            };

            const std::array<vk::ImageMemoryBarrier2, 3> prime_dst{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = d2d_img,
                 .subresourceRange = color_rng},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = ddp_img,
                 .subresourceRange = depth_rng},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = sc_prv_img,
                 .subresourceRange = color_rng},
            }};
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = u32(prime_dst.size()),
                .pImageMemoryBarriers = prime_dst.data(),
            });

            const vk::ClearColorValue zero_col{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
            const vk::ClearDepthStencilValue one_depth{1.0f, 0u};
            cmdbuf.clearColorImage(d2d_img, vk::ImageLayout::eTransferDstOptimal, &zero_col, 1u,
                                   &color_rng);
            cmdbuf.clearDepthStencilImage(ddp_img, vk::ImageLayout::eTransferDstOptimal, &one_depth,
                                          1u, &depth_rng);
            cmdbuf.clearColorImage(sc_prv_img, vk::ImageLayout::eTransferDstOptimal, &zero_col, 1u,
                                   &color_rng);
        } else {
            // Serialize previous frame's Inject read against current frame's Resolve read-modify-write.
            buf_pre[buf_pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderStorageWrite,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = scene_state_b,
                .offset = 0u,
                .size = sizeof(VolFogSceneState),
            };
        }

        std::array<vk::ImageMemoryBarrier2, 4> pre_imgs{};
        u32 pre_img_n = 0u;
        if (need_prime) {
            pre_imgs[pre_img_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = d2d_img,
                .subresourceRange = color_rng,
            };
            pre_imgs[pre_img_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                .image = ddp_img,
                .subresourceRange = depth_rng,
            };
            pre_imgs[pre_img_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = sc_prv_img,
                .subresourceRange = color_rng,
            };
        }
        pre_imgs[pre_img_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = sc_cur_img,
            .subresourceRange = color_rng,
        };

        const vk::MemoryBarrier2 read_inputs_mem{
            .srcStageMask = vk::PipelineStageFlagBits2::eLateFragmentTests |
                            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                             vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
        };
        cmdbuf.pipelineBarrier2({
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &read_inputs_mem,
            .bufferMemoryBarrierCount = buf_pre_n,
            .pBufferMemoryBarriers = buf_pre.data(),
            .imageMemoryBarrierCount = pre_img_n,
            .pImageMemoryBarriers = pre_imgs.data(),
        });

        const vk::DescriptorBufferInfo ubo_info{ubo_b, 0u, sizeof(VolFogUbo)};
        const vk::DescriptorImageInfo prev_info{VK_NULL_HANDLE, sc_prv_v,
                                                vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dst_info{VK_NULL_HANDLE, sc_cur_v, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo lin_info{lin_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo pt_info{pt_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo sh_info{sh_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

        // Pass 0: Resolve single coherent scene atmospheric LightSet (1 workgroup = 256 threads).
        const std::array<vk::WriteDescriptorSet, 7> res_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &g0_img_info},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &depth_img_info},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &pt_info},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dir_s1_info},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &fog_s1_info},
            {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &scene_state_info},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, res_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, res_l, 0u, res_writes);
        cmdbuf.dispatch(1u, 1u, 1u);

        const vk::BufferMemoryBarrier2 post_resolve{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = scene_state_b,
            .offset = 0u,
            .size = sizeof(VolFogSceneState),
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &post_resolve,
        });

        // Pass 1: 3D froxel media injection + CSM shafts + clustered halos + temporal reprojection.
        const std::array<vk::WriteDescriptorSet, 14> writes{{
            {.dstBinding = 0,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
            {.dstBinding = 1,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &prev_info},
            {.dstBinding = 2,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &dst_info},
            {.dstBinding = 3,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &csm_img_info},
            {.dstBinding = 4,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &csm_dyn_info},
            {.dstBinding = 5,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &scene_state_info},
            {.dstBinding = 6,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &lin_info},
            {.dstBinding = 7,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &sh_info},
            {.dstBinding = 8,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &csm_s1_info},
            {.dstBinding = 9,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &csm_s2_info},
            {.dstBinding = 10, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cl_lights_info},
            {.dstBinding = 11, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cl_grid_info},
            {.dstBinding = 12, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cl_indices_info},
            {.dstBinding = 13, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cl_spots_info},
        }};

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, inj_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, inj_l, 0u, writes);
        cmdbuf.dispatch(gx, gy, gd);

        const std::array<vk::ImageMemoryBarrier2, 2> post_inject{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = sc_cur_img,
             .subresourceRange = color_rng},
            {.srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
             .srcAccessMask = vk::AccessFlagBits2::eNone,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
             .oldLayout = vk::ImageLayout::eUndefined,
             .newLayout = vk::ImageLayout::eGeneral,
             .image = int_img,
             .subresourceRange = color_rng},
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(post_inject.size()),
            .pImageMemoryBarriers = post_inject.data(),
        });
    });

    // Pass 2: VolumetricFog:Integrate
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A73F002ULL, gw, gh, gd), [gw, gh, gd] {
            return fmt::format("VolumetricFog:Integrate {}x{}x{} [VULKAN-NATIVE]", gw, gh, gd);
        });
    }
    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange color_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::DescriptorBufferInfo ubo_info{ubo_b, 0u, sizeof(VolFogUbo)};
        const vk::DescriptorImageInfo src_info{VK_NULL_HANDLE, sc_cur_v,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dst_info{VK_NULL_HANDLE, int_v, vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 3> writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &src_info},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &dst_info},
        }};

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, int_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, int_l, 0u, writes);
        cmdbuf.dispatch(gx, gy, 1u);

        std::array<vk::ImageMemoryBarrier2, 2> post_integrate{};
        u32 post_n = 0u;
        post_integrate[post_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = int_img,
            .subresourceRange = color_rng,
        };
        if (!defer_apply) {
            // Explicit ColorAttachmentOutput serialization after `ps_32e47788` / `NativeSsr`
            // (0 SYNC-HAZARD under Vulkan Synchronization Validation).
            post_integrate[post_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = hdr_img_h,
                .subresourceRange = color_rng,
            };
        }
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = post_n,
            .pImageMemoryBarriers = post_integrate.data(),
        });
    });

    if (defer_apply) {
        pending_apply_ = true;
        pending_mode_ = mode;
        pending_apply_pc_ = apply_pc;
        scheduler_.BumpDescriptorStateEpoch();
        scheduler_.BumpPushConstantsEpoch();
        return true;
    }

    // Pass 3: VolumetricFog:Apply (Immediate fallback when NativePostFX is disabled / Yebis2 mode)
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A73F003ULL, w, h, static_cast<u32>(mode)), [w, h, mode] {
            return fmt::format("VolumetricFog:Apply {}x{} ({}) [VULKAN-NATIVE]", w, h,
                               mode >= 2 ? "Atmospheric" : "Subtle");
        });
    }
    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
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

        const vk::DescriptorImageInfo vol_info{VK_NULL_HANDLE, int_v,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dep_info{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
        const vk::DescriptorImageInfo lin_info{lin_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo pt_info{pt_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

        const std::array<vk::WriteDescriptorSet, 4> writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &vol_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_info},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,      .pImageInfo = &lin_info},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,      .pImageInfo = &pt_info},
        }};

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, apply_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, app_l, 0u, writes);
        cmdbuf.pushConstants(app_l, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(apply_pc),
                             &apply_pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
    });

    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    // Vulkan 1.3 Section 10.1: binding `apply_pipe` disturbs dynamic graphics states.
    scheduler_.GetDynamicState().Invalidate();
    return true;
}

bool VkVolumetricFog::ApplyDeferred(vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                    vk::Image proxy_img, vk::ImageLayout proxy_restore_layout,
                                    u32 w, u32 h, vk::ImageView depth_view,
                                    vk::ImageLayout depth_layout) {
    const bool armed = pending_apply_;
    pending_apply_ = false;
    if (!armed || !targets_allocated_ || !integrated_view_ || !hdr_rt_view || !depth_view ||
        w < 64u || h < 64u) {
        return false;
    }
    const vk::Pipeline apply_pipe = GetOrCreateApplyPipeline(hdr_format);
    if (!apply_pipe) {
        return false;
    }

    const vk::ImageView int_v = *integrated_view_;
    const vk::Sampler lin_samp = *linear_clamp_sampler_;
    const vk::Sampler pt_samp = *point_clamp_sampler_;
    const vk::PipelineLayout app_l = *apply_pipe_layout_;
    const VolFogApplyPushConstants apply_pc = pending_apply_pc_;
    const int mode = pending_mode_;

    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_VolFog);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A73F003ULL, w, h, static_cast<u32>(mode)), [w, h, mode] {
            return fmt::format("VolumetricFog:Apply {}x{} ({}) [VULKAN-NATIVE]", w, h,
                               mode >= 2 ? "Atmospheric" : "Subtle");
        });
    }
    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange color_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        if (proxy_img != VK_NULL_HANDLE) {
            const vk::ImageMemoryBarrier2 pre_proxy{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = proxy_restore_layout,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = color_rng,
            };
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &pre_proxy,
            });
        }

        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_rt_view,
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

        const vk::DescriptorImageInfo vol_info{VK_NULL_HANDLE, int_v,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dep_info{VK_NULL_HANDLE, depth_view, depth_layout};
        const vk::DescriptorImageInfo lin_info{lin_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo pt_info{pt_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

        const std::array<vk::WriteDescriptorSet, 4> writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &vol_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_info},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,      .pImageInfo = &lin_info},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,      .pImageInfo = &pt_info},
        }};

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, apply_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, app_l, 0u, writes);
        cmdbuf.pushConstants(app_l, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(apply_pc),
                             &apply_pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();

        if (proxy_img != VK_NULL_HANDLE) {
            const vk::ImageMemoryBarrier2 post_proxy{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = proxy_restore_layout,
                .image = proxy_img,
                .subresourceRange = color_rng,
            };
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &post_proxy,
            });
        }
    });

    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    scheduler_.GetDynamicState().Invalidate();
    return true;
}

bool VkVolumetricFog::RunComputeValidationReadback(
    const VolFogUbo& in_ubo, std::vector<std::array<float, 4>>& out_column) {
    out_column.clear();
    if (!EnsureInit() || !EnsureTargets()) {
        return false;
    }

    const u32 gw = profile_.width;
    const u32 gh = profile_.height;
    const u32 gd = profile_.depth;
    const u32 gx = (gw + 7u) / 8u;
    const u32 gy = (gh + 7u) / 8u;

    VolFogUbo ubo = in_ubo;
    ubo.grid_dims[0] = gw;
    ubo.grid_dims[1] = gh;
    ubo.grid_dims[2] = gd;

    const VmaAllocator allocator = instance_.GetAllocator();
    const VkDeviceSize rb_bytes = VkDeviceSize(gd) * 8u; // RGBA16F = 8 bytes/voxel
    VkBuffer rb_buf = VK_NULL_HANDLE;
    VmaAllocation rb_alloc = VK_NULL_HANDLE;
    VmaAllocationInfo rb_info{};
    {
        const VkBufferCreateInfo bci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = rb_bytes,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        const VmaAllocationCreateInfo aci{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO,
        };
        if (vmaCreateBuffer(allocator, &bci, &aci, &rb_buf, &rb_alloc, &rb_info) != VK_SUCCESS ||
            !rb_info.pMappedData) {
            if (rb_buf != VK_NULL_HANDLE) {
                vmaDestroyBuffer(allocator, rb_buf, rb_alloc);
            }
            return false;
        }
    }

    const u32 cur_slot = ping_pong_ & 1u;
    const u32 prev_slot = cur_slot ^ 1u;
    ping_pong_ ^= 1u;
    const bool need_prime = !targets_primed_;
    targets_primed_ = true;

    const vk::Image sc_cur_img = vk::Image(scatter_vol_[cur_slot]);
    const vk::Image sc_prv_img = vk::Image(scatter_vol_[prev_slot]);
    const vk::Image int_img = vk::Image(integrated_vol_);
    const vk::Image d2d_img = vk::Image(dummy_2d_img_);
    const vk::Image ddp_img = vk::Image(dummy_depth_img_);
    const vk::ImageView sc_cur_v = *scatter_view_[cur_slot];
    const vk::ImageView sc_prv_v = *scatter_view_[prev_slot];
    const vk::ImageView int_v = *integrated_view_;
    const vk::ImageView d2d_v = *dummy_2d_view_;
    const vk::ImageView ddp_v = *dummy_depth_view_;
    const vk::Sampler lin_samp = *linear_clamp_sampler_;
    const vk::Sampler pt_samp = *point_clamp_sampler_;
    const vk::Sampler sh_samp = *shadow_cmp_sampler_;
    const vk::Buffer ubo_b = ubo_buf_;
    const vk::Buffer dummy_sb = dummy_ssbo_buf_;
    const vk::Buffer scene_state_b = scene_state_buf_;
    const vk::Pipeline res_p = *resolve_pipeline_;
    const vk::PipelineLayout res_l = *resolve_pipe_layout_;
    const vk::Pipeline inj_p = *inject_pipeline_;
    const vk::PipelineLayout inj_l = *inject_pipe_layout_;
    const vk::Pipeline int_p = *integrate_pipeline_;
    const vk::PipelineLayout int_l = *integrate_pipe_layout_;

    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange color_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageSubresourceRange depth_rng{vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u};

        const vk::BufferMemoryBarrier2 ubo_war{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eUniformRead |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = ubo_b,
            .offset = 0u,
            .size = sizeof(ubo),
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &ubo_war,
        });
        cmdbuf.updateBuffer(ubo_b, 0u, sizeof(ubo), &ubo);
        cmdbuf.fillBuffer(dummy_sb, 0u, 256u, 0u);
        cmdbuf.fillBuffer(scene_state_b, 0u, sizeof(VolFogSceneState), 0u);

        if (need_prime) {
            const std::array<vk::ImageMemoryBarrier2, 3> prime_dst{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = d2d_img,
                 .subresourceRange = color_rng},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = ddp_img,
                 .subresourceRange = depth_rng},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = sc_prv_img,
                 .subresourceRange = color_rng},
            }};
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = u32(prime_dst.size()),
                .pImageMemoryBarriers = prime_dst.data(),
            });
            const vk::ClearColorValue zero_col{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
            const vk::ClearDepthStencilValue one_depth{1.0f, 0u};
            cmdbuf.clearColorImage(d2d_img, vk::ImageLayout::eTransferDstOptimal, &zero_col, 1u,
                                   &color_rng);
            cmdbuf.clearDepthStencilImage(ddp_img, vk::ImageLayout::eTransferDstOptimal, &one_depth,
                                          1u, &depth_rng);
            cmdbuf.clearColorImage(sc_prv_img, vk::ImageLayout::eTransferDstOptimal, &zero_col, 1u,
                                   &color_rng);
        }

        const std::array<vk::BufferMemoryBarrier2, 3> buf_pre{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eUniformRead,
             .buffer = ubo_b,
             .offset = 0u,
             .size = sizeof(ubo)},
            {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
             .buffer = dummy_sb,
             .offset = 0u,
             .size = 256u},
            {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
             .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                              vk::AccessFlagBits2::eShaderStorageWrite,
             .buffer = scene_state_b,
             .offset = 0u,
             .size = sizeof(VolFogSceneState)},
        }};

        std::array<vk::ImageMemoryBarrier2, 4> pre_imgs{};
        u32 pre_n = 0u;
        if (need_prime) {
            pre_imgs[pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = d2d_img,
                .subresourceRange = color_rng,
            };
            pre_imgs[pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                .image = ddp_img,
                .subresourceRange = depth_rng,
            };
            pre_imgs[pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = sc_prv_img,
                .subresourceRange = color_rng,
            };
        }
        pre_imgs[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = sc_cur_img,
            .subresourceRange = color_rng,
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(buf_pre.size()),
            .pBufferMemoryBarriers = buf_pre.data(),
            .imageMemoryBarrierCount = pre_n,
            .pImageMemoryBarriers = pre_imgs.data(),
        });

        const vk::DescriptorBufferInfo ubo_info{ubo_b, 0u, sizeof(VolFogUbo)};
        const vk::DescriptorBufferInfo dummy_b{dummy_sb, 0u, 256u};
        const vk::DescriptorBufferInfo scene_state_b_info{scene_state_b, 0u, sizeof(VolFogSceneState)};
        const vk::DescriptorImageInfo prev_info{VK_NULL_HANDLE, sc_prv_v,
                                                vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dst_info{VK_NULL_HANDLE, sc_cur_v, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo ddp_info{VK_NULL_HANDLE, ddp_v,
                                               vk::ImageLayout::eDepthStencilReadOnlyOptimal};
        const vk::DescriptorImageInfo d2d_info{VK_NULL_HANDLE, d2d_v,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo lin_info{lin_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo pt_info{pt_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo sh_info{sh_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

        const std::array<vk::WriteDescriptorSet, 7> res_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &d2d_info},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &ddp_info},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &pt_info},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &scene_state_b_info},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, res_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, res_l, 0u, res_writes);
        cmdbuf.dispatch(1u, 1u, 1u);

        const vk::BufferMemoryBarrier2 post_res{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
            .buffer = scene_state_b,
            .offset = 0u,
            .size = sizeof(VolFogSceneState),
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &post_res,
        });

        const std::array<vk::WriteDescriptorSet, 14> inj_writes{{
            {.dstBinding = 0,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
            {.dstBinding = 1,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &prev_info},
            {.dstBinding = 2,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &dst_info},
            {.dstBinding = 3,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &ddp_info},
            {.dstBinding = 4,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &ddp_info},
            {.dstBinding = 5,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &scene_state_b_info},
            {.dstBinding = 6,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &lin_info},
            {.dstBinding = 7,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &sh_info},
            {.dstBinding = 8,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 9,  .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 10, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 11, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 12, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
            {.dstBinding = 13, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dummy_b},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, inj_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, inj_l, 0u, inj_writes);
        cmdbuf.dispatch(gx, gy, gd);

        const std::array<vk::ImageMemoryBarrier2, 2> mid_b{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = sc_cur_img,
             .subresourceRange = color_rng},
            {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
             .oldLayout = vk::ImageLayout::eUndefined,
             .newLayout = vk::ImageLayout::eGeneral,
             .image = int_img,
             .subresourceRange = color_rng},
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(mid_b.size()),
            .pImageMemoryBarriers = mid_b.data(),
        });

        const vk::DescriptorImageInfo src_int{VK_NULL_HANDLE, sc_cur_v,
                                              vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dst_int{VK_NULL_HANDLE, int_v, vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 3> int_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &src_int},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &dst_int},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, int_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, int_l, 0u, int_writes);
        cmdbuf.dispatch(gx, gy, 1u);

        const vk::ImageMemoryBarrier2 to_src{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .image = int_img,
            .subresourceRange = color_rng,
        };
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &to_src,
        });

        const vk::BufferImageCopy region{
            .bufferOffset = 0u,
            .bufferRowLength = 0u,
            .bufferImageHeight = 0u,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .imageOffset = {s32(gw / 2u), s32(gh / 2u), 0},
            .imageExtent = {1u, 1u, gd},
        };
        cmdbuf.copyImageToBuffer(int_img, vk::ImageLayout::eTransferSrcOptimal, vk::Buffer(rb_buf),
                                 1u, &region);

        const vk::BufferMemoryBarrier2 post_copy{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            .buffer = vk::Buffer(rb_buf),
            .offset = 0u,
            .size = rb_bytes,
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &post_copy,
        });
    });

    scheduler_.Finish();
    vmaInvalidateAllocation(allocator, rb_alloc, 0u, rb_bytes);

    out_column.resize(gd);
    const auto* halfs = static_cast<const u16*>(rb_info.pMappedData);
    for (u32 z = 0u; z < gd; ++z) {
        out_column[z] = {
            HalfToFloat(halfs[z * 4u + 0u]),
            HalfToFloat(halfs[z * 4u + 1u]),
            HalfToFloat(halfs[z * 4u + 2u]),
            HalfToFloat(halfs[z * 4u + 3u]),
        };
    }

    vmaDestroyBuffer(allocator, rb_buf, rb_alloc);
    return true;
}

} // namespace Vulkan

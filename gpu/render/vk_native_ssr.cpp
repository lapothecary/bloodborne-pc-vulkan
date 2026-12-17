// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Compute Hi-Z Screen-Space Reflections (replaces Kyo's PS4 binary SSR hack).
#include "render/vk_native_ssr.h"

#include <algorithm>
#include <cstdio>
#include <fmt/format.h>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/native_ssr_composite_frag.h"
#include "bbgpu/shaders/native_ssr_hiz_comp.h"
#include "bbgpu/shaders/native_ssr_radiance_spd_comp.h"
#include "bbgpu/shaders/native_ssr_trace_comp.h"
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
    u32 gen_mips;
    u32 pad0;
};
static_assert(sizeof(SsrHiZPush) == 48u);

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
};
static_assert(sizeof(SsrTracePush) == 32u);

struct SsrCompPush {
    u32 d0_offset;
    u32 d1_offset;
    u32 flags;
    u32 pad0;
};
static_assert(sizeof(SsrCompPush) == 16u);

} // namespace

NativeSsr::NativeSsr(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_} {}

NativeSsr::~NativeSsr() = default;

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

    // 1. Hi-Z Min-Depth Pyramid Compute Pipeline (native_ssr_hiz.comp)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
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

    // 3. Hi-Z SSR Raymarch Compute Pipeline (native_ssr_trace.comp)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 8> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4, .descriptorType = vk::DescriptorType::eSampledImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5, .descriptorType = vk::DescriptorType::eSampler,       .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6, .descriptorType = vk::DescriptorType::eStorageImage,  .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 7, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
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
        const vk::ShaderModule mod = CompileSPV(NATIVE_SSR_TRACE_COMP, device);
        trace_pipeline = Check<"create native ssr trace pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = mod, .pName = "main"},
                    .layout = *trace_layout,
                }));
        device.destroyShaderModule(mod);
    }

    // 4. Joint-Bilateral PBR Composite Graphics Pipeline Layout (native_ssr_composite.frag)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 11> bindings{{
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

    if (allocated_full_w == full_w && allocated_full_h == full_h &&
        allocated_ultra == ultra_mode && hiz_full_view && rad_full_view && trace_view) {
        return true;
    }

    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    // Compute exact mip count up to kPyramidMips (5 mips: 1/2 .. 1/32 of full-res).
    u32 mips = 1u;
    u32 mw = half_w;
    u32 mh = half_h;
    while (mips < kPyramidMips && (mw > 1u || mh > 1u)) {
        mw = std::max(mw / 2u, 1u);
        mh = std::max(mh / 2u, 1u);
        ++mips;
    }

    // Release old views & images cleanly.
    hiz_full_view.reset();
    rad_full_view.reset();
    trace_view.reset();
    for (auto& v : hiz_mip_views) {
        v.reset();
    }
    for (auto& v : rad_mip_views) {
        v.reset();
    }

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

    trace_img = VideoCore::HostImage(device, allocator);
    trace_img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {tw, th, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    trace_view = Check<"create native ssr trace view">(device.createImageViewUnique({
        .image = vk::Image(trace_img),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));

    trace_extent = vk::Extent2D{tw, th};
    allocated_full_w = full_w;
    allocated_full_h = full_h;
    allocated_mips = mips;
    allocated_ultra = ultra_mode;
    return true;
}

void NativeSsr::ReleaseDisabledTargets() {
    if (BbSettings::EffectiveSsrMode() != 0) {
        return;
    }
    if (!hiz_full_view && !rad_full_view && !trace_view) {
        return;
    }
    scheduler.Finish();
    hiz_full_view.reset();
    rad_full_view.reset();
    trace_view.reset();
    for (auto& v : hiz_mip_views) {
        v.reset();
    }
    for (auto& v : rad_mip_views) {
        v.reset();
    }
    hiz_pyramid = VideoCore::HostImage{};
    rad_pyramid = VideoCore::HostImage{};
    trace_img = VideoCore::HostImage{};
    allocated_full_w = 0u;
    allocated_full_h = 0u;
    allocated_mips = 0u;
    allocated_ultra = false;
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
                        vk::Image proxy_img, u32 proxy_w, u32 proxy_h) {
    if (mode <= 0 || !in.valid || !EnsureInit()) {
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
    const vk::Image tr_img = vk::Image(trace_img);
    const vk::ImageView hiz_all_v = *hiz_full_view;
    const vk::ImageView rad_all_v = *rad_full_view;
    const vk::ImageView rad_m0_v = *rad_mip_views[0];
    const vk::ImageView tr_v = *trace_view;
    const vk::Sampler samp = *trilinear_sampler;
    const u32 mips = allocated_mips;
    const vk::Extent2D tr_ext = trace_extent;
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
    const vk::Pipeline tr_p = *trace_pipeline;
    const vk::PipelineLayout tr_l = *trace_layout;
    const vk::PipelineLayout comp_l = *comp_layout;

    // Passes 1 + 2: Hi-Z Depth Pyramid + Pre-VFX Glossy Radiance Pyramid
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ssr_HiZAndMips);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A71FE10ULL, [hiz_ext, mips] {
            return fmt::format("NativeSSR: HiZ + Radiance SPD {}x{} ({} mips) [VULKAN-NATIVE]",
                               hiz_ext[0].width, hiz_ext[0].height, mips);
        });
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange all_mips{vk::ImageAspectFlagBits::eColor, 0u, mips, 0u, 1u};
        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};

        std::array<vk::ImageMemoryBarrier2, 4> pre{};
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
            .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = tr_img,
            .subresourceRange = one_mip,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = pre_n, .pImageMemoryBarriers = pre.data()});

        const u32 spd_gx = (hiz_ext[0].width + 31u) / 32u;
        const u32 spd_gy = (hiz_ext[0].height + 31u) / 32u;

        // Pass 1: Hi-Z Min-Z Depth Pyramid
        {
            const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
            std::array<vk::DescriptorImageInfo, kPyramidMips> outs{};
            for (u32 m = 0u; m < kPyramidMips; ++m) {
                outs[m] = {VK_NULL_HANDLE, hiz_mv[m], vk::ImageLayout::eGeneral};
            }
            const std::array<vk::WriteDescriptorSet, 6> writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &d_in},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[0]},
                {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[1]},
                {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[2]},
                {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[3]},
                {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &outs[4]},
            }};
            const SsrHiZPush pc{
                hiz_ext[0].width, hiz_ext[0].height,
                hiz_ext[1].width, hiz_ext[1].height,
                hiz_ext[2].width, hiz_ext[2].height,
                hiz_ext[3].width, hiz_ext[3].height,
                hiz_ext[4].width, hiz_ext[4].height,
                mips, 0u,
            };
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, hiz_p);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, hiz_l, 0, writes);
            cmdbuf.pushConstants(hiz_l, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
            cmdbuf.dispatch(spd_gx, spd_gy, 1u);
        }

        // Pass 2: Pre-VFX Glossy Radiance Pyramid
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

        // Pyramids ready for sampling in Pass 3 (and rad_mip0 in Pass 4).
        const std::array<vk::ImageMemoryBarrier2, 2> pyr_ready{{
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
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(pyr_ready.size()),
                                 .pImageMemoryBarriers = pyr_ready.data()});
    });

    // Pass 3: Hi-Z Compute Raymarch
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ssr_Raymarch);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A71FE11ULL, [tr_ext, ultra_mode] {
            return fmt::format("NativeSSR: Hi-Z Raymarch {}x{} ({}) [VULKAN-NATIVE]",
                               tr_ext.width, tr_ext.height, ultra_mode ? "Ultra" : "Standard");
        });
    }
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view,
                                           vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo hiz_in{VK_NULL_HANDLE, hiz_all_v,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rad_in{VK_NULL_HANDLE, rad_all_v,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gl_in{VK_NULL_HANDLE, in.gloss_view,
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_in{VK_NULL_HANDLE, in.normal_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo tr_out{VK_NULL_HANDLE, tr_v, vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 8> writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &d_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &hiz_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &rad_in},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &gl_in},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,  .pImageInfo = &nrm_in},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,       .pImageInfo = &samp_in},
            {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,  .pImageInfo = &tr_out},
            {.dstBinding = 7, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo1_info},
        }};
        const SsrTracePush pc{
            tr_ext.width,
            tr_ext.height,
            w,
            h,
            in.d0_dword_offset,
            ultra_mode ? 1u : 0u,
            mips > 0u ? (mips - 1u) : 0u,
            mips > 0u ? (mips - 1u) : 0u,
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, tr_p);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, tr_l, 0, writes);
        cmdbuf.pushConstants(tr_l, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
        cmdbuf.dispatch((tr_ext.width + 15u) / 16u, (tr_ext.height + 15u) / 16u, 1u);

        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageMemoryBarrier2 tr_ready{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = tr_img,
            .subresourceRange = one_mip,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &tr_ready});
    });

    // Transition HDR target back to ColorAttachmentOptimal for Pass 4 additive PBR composite.
    if (!use_proxy) {
        runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                        vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        vk::AccessFlagBits2::eColorAttachmentRead |
                            vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime.FlushBarriers();
    }

    // Pass 4: Full-Res Depth+Normal Bilateral Filter & Energy-Conserving PBR Composite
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

        const vk::DescriptorImageInfo tr_in{VK_NULL_HANDLE, tr_v,
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, in.depth_view,
                                           vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gl_in{VK_NULL_HANDLE, in.gloss_view,
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_in{VK_NULL_HANDLE, in.normal_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo spc_in{VK_NULL_HANDLE, in.spec_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo ao_in{VK_NULL_HANDLE, in.ao_view,
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo env_in{VK_NULL_HANDLE, in.env_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rad0_in{VK_NULL_HANDLE, rad_m0_v,
                                              vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const std::array<vk::WriteDescriptorSet, 11> writes{{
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
        }};
        const SsrCompPush pc{
            in.d0_dword_offset,
            in.d1_dword_offset,
            (ultra_mode ? 1u : 0u) | (spec_ao_on ? 2u : 0u),
            0u,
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

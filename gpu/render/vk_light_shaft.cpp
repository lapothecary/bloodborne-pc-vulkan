// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_light_shaft.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_toggles.h"
#include "textures/image.h"
#include "textures/image_view.h"
#include "textures/texture_cache.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/light_shaft_composite_frag.h"
#include "bbgpu/shaders/light_shaft_radial_frag.h"

namespace Vulkan {

LightShaftCompute::LightShaftCompute(const Instance& instance_, Scheduler& scheduler_,
                                     Runtime& runtime_, VideoCore::TextureCache& texture_cache_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      texture_cache{texture_cache_}, half_img{instance_.GetDevice(), instance_.GetAllocator()} {}

LightShaftCompute::~LightShaftCompute() = default;

bool LightShaftCompute::Enabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_LIGHTSHAFT_HLE");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

void LightShaftCompute::EnsurePipelines() {
    if (radial_pipeline && comp_pipeline) {
        return;
    }
    const vk::Device dev = instance.GetDevice();

    linear_clamp_sampler = Check<"light shaft sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = 0.0f,
    }));

    const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
        {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eFragment},
        {1, vk::DescriptorType::eSampler, 1, vk::ShaderStageFlagBits::eFragment},
    }};
    desc_layout = Check<"light shaft dsl">(dev.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::DescriptorSetLayout dsl = *desc_layout;

    const vk::PushConstantRange radial_pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        .size = sizeof(RadialPush),
    };
    radial_pipe_layout = Check<"light shaft radial layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &radial_pc_range,
    }));
    comp_pipe_layout = Check<"light shaft comp layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
    }));

    const vk::ShaderModule vs = CompileSPV(FULLSCREEN_VERT, dev);
    const vk::ShaderModule radial_fs = CompileSPV(LIGHT_SHAFT_RADIAL_FRAG, dev);
    const vk::ShaderModule comp_fs = CompileSPV(LIGHT_SHAFT_COMPOSITE_FRAG, dev);
    ASSERT_MSG(vs && radial_fs && comp_fs, "light shaft shaders failed to compile");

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
    const std::array<vk::DynamicState, 2> dyn_states{{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    }};
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::Format color_fmt = vk::Format::eR16G16B16A16Sfloat;
    const vk::PipelineRenderingCreateInfo rend{
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_fmt,
    };

    // 1. Half-res FP16 radial pass (pure Graphics, DCC preserved, no blend).
    {
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
            {.stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            {.stage = vk::ShaderStageFlagBits::eFragment, .module = radial_fs, .pName = "main"},
        }};
        const vk::PipelineColorBlendAttachmentState cb_att{
            .blendEnable = VK_FALSE,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        const vk::PipelineColorBlendStateCreateInfo cb{
            .attachmentCount = 1,
            .pAttachments = &cb_att,
        };
        radial_pipeline = Check<"light shaft radial pipe">(dev.createGraphicsPipelineUnique(
            {}, {.pNext = &rend,
                 .stageCount = static_cast<u32>(stages.size()),
                 .pStages = stages.data(),
                 .pVertexInputState = &vi,
                 .pInputAssemblyState = &ia,
                 .pViewportState = &vp,
                 .pRasterizationState = &rs,
                 .pMultisampleState = &ms,
                 .pColorBlendState = &cb,
                 .pDynamicState = &dyn,
                 .layout = *radial_pipe_layout}));
        SetObjectName(dev, *radial_pipeline, "light_shaft_radial.frag");
    }

    // 2. Full-res sparse bilinear additive composite (discards black lower-screen pixels).
    {
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
            {.stage = vk::ShaderStageFlagBits::eVertex, .module = vs, .pName = "main"},
            {.stage = vk::ShaderStageFlagBits::eFragment, .module = comp_fs, .pName = "main"},
        }};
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
        comp_pipeline = Check<"light shaft comp pipe">(dev.createGraphicsPipelineUnique(
            {}, {.pNext = &rend,
                 .stageCount = static_cast<u32>(stages.size()),
                 .pStages = stages.data(),
                 .pVertexInputState = &vi,
                 .pInputAssemblyState = &ia,
                 .pViewportState = &vp,
                 .pRasterizationState = &rs,
                 .pMultisampleState = &ms,
                 .pColorBlendState = &cb,
                 .pDynamicState = &dyn,
                 .layout = *comp_pipe_layout}));
        SetObjectName(dev, *comp_pipeline, "light_shaft_composite.frag");
    }

    dev.destroyShaderModule(vs);
    dev.destroyShaderModule(radial_fs);
    dev.destroyShaderModule(comp_fs);
}

void LightShaftCompute::EnsureHalfTarget(u32 w, u32 h) {
    if (half_img && half_view && half_w == w && half_h == h) {
        return;
    }
    const vk::Device dev = instance.GetDevice();
    if (half_img) {
        scheduler.Finish();
    }
    half_view.reset();
    half_img = VideoCore::HostImage(dev, instance.GetAllocator());
    half_img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {w, h, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    half_view = Check<"light shaft half view">(dev.createImageViewUnique({
        .image = vk::Image(half_img),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    half_w = w;
    half_h = h;
}

bool LightShaftCompute::TryDispatch(VideoCore::ImageId src_id, u32 src_mip, u32 src_layer,
                                    VideoCore::ImageId dst_id, u32 dst_mip, u32 dst_layer,
                                    const u8* cb_ptr, u32 cb_size_bytes, bool ign_enable) {
    if (!Enabled() || !src_id || !dst_id || src_id == dst_id || !cb_ptr || cb_size_bytes < 280u) {
        return false;
    }

    auto& src_img = texture_cache.GetImage(src_id);
    auto& dst_img = texture_cache.GetImage(dst_id);
    src_mip = std::min(src_mip, src_img.info.resources.levels - 1u);
    src_layer = std::min(src_layer, src_img.info.resources.layers - 1u);
    dst_mip = std::min(dst_mip, dst_img.info.resources.levels - 1u);
    dst_layer = std::min(dst_layer, dst_img.info.resources.layers - 1u);

    if (dst_img.info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        src_img.info.num_samples != 1u || dst_img.info.num_samples != 1u ||
        src_img.info.props.is_depth || dst_img.info.props.is_depth) {
        return false;
    }

    const u32 sw = std::max(1u, src_img.info.size.width >> src_mip);
    const u32 sh = std::max(1u, src_img.info.size.height >> src_mip);
    const u32 dw = std::max(1u, dst_img.info.size.width >> dst_mip);
    const u32 dh = std::max(1u, dst_img.info.size.height >> dst_mip);
    if (sw >= dw || sh >= dh || sw < 64u || sh < 64u) {
        return false;
    }

    u32 cb_u[70];
    std::memcpy(cb_u, cb_ptr, sizeof(cb_u));
    auto cb_f = [&](u32 idx) noexcept {
        f32 v;
        std::memcpy(&v, &cb_u[idx], sizeof(v));
        return v;
    };
    const f32 decay = cb_f(60u);
    const f32 weight = cb_f(61u);
    const f32 density = cb_f(62u);
    const f32 exposure = cb_f(63u);
    const s32 num_samples = static_cast<s32>(cb_u[66u]);
    const f32 lx = cb_f(68u);
    const f32 ly = cb_f(69u);

    if (!std::isfinite(decay) || !std::isfinite(weight) || !std::isfinite(density) ||
        !std::isfinite(exposure) || !std::isfinite(lx) || !std::isfinite(ly) ||
        num_samples < 0 || num_samples > 128) {
        return false;
    }
    if (num_samples == 0 || exposure <= 0.0f || weight <= 0.0f) {
        return true;
    }

    EnsurePipelines();
    EnsureHalfTarget(sw, sh);

    const VideoCore::SubresourceRange src_range{
        .base = {src_mip, src_layer},
        .extent = {1u, 1u},
    };
    const VideoCore::SubresourceRange dst_range{
        .base = {dst_mip, dst_layer},
        .extent = {1u, 1u},
    };

    scheduler.EndRendering();
    runtime.Transit(&src_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead,
                    src_range);
    runtime.Transit(&dst_img, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    vk::AccessFlagBits2::eColorAttachmentRead |
                        vk::AccessFlagBits2::eColorAttachmentWrite,
                    dst_range);
    runtime.FlushBarriers();

    VideoCore::ImageViewInfo src_vi{};
    src_vi.type = Gcn::ImageType::Color2D;
    src_vi.format = src_img.info.pixel_format;
    src_vi.range = src_range;
    src_vi.is_storage = false;
    const vk::ImageView src_view = *src_img.FindView(src_vi).image_view;

    VideoCore::ImageViewInfo dst_vi{};
    dst_vi.type = Gcn::ImageType::Color2D;
    dst_vi.format = vk::Format::eR16G16B16A16Sfloat;
    dst_vi.range = dst_range;
    dst_vi.is_storage = false;
    const vk::ImageView dst_view = *dst_img.FindView(dst_vi).image_view;

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Def_SkyFogShafts);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A71FE61ULL, [sw, sh, dw, dh] {
            return fmt::format("LightShaftHLE: {}x{} -> {}x{} [VULKAN-NATIVE]", sw, sh, dw, dh);
        });
    }

    const RadialPush pc{
        .num_samples = num_samples,
        .ign_enable = ign_enable ? 1u : 0u,
        .decay = decay,
        .weight = weight,
        .density = density,
        .exposure = exposure,
        .light_x = lx,
        .light_y = ly,
    };

    const vk::Image h_img = vk::Image(half_img);
    const vk::ImageView h_view = *half_view;
    const vk::Sampler samp = *linear_clamp_sampler;
    const vk::Pipeline r_pipe = *radial_pipeline;
    const vk::PipelineLayout r_lay = *radial_pipe_layout;
    const vk::Pipeline c_pipe = *comp_pipeline;
    const vk::PipelineLayout c_lay = *comp_pipe_layout;

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const vk::ImageMemoryBarrier2 to_att{
            .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .image = h_img,
            .subresourceRange = one_range,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_att});

        const vk::DescriptorImageInfo src_info{VK_NULL_HANDLE, src_view,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo samp_info{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const std::array<vk::WriteDescriptorSet, 2> r_writes{{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &src_info},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampler,
             .pImageInfo = &samp_info},
        }};
        const vk::RenderingAttachmentInfo half_att{
            .imageView = h_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, r_pipe);
        cmdbuf.setViewport(
            0, vk::Viewport{0.0f, 0.0f, static_cast<f32>(sw), static_cast<f32>(sh), 0.0f, 1.0f});
        cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, {sw, sh}});
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, r_lay, 0, r_writes);
        cmdbuf.pushConstants(r_lay, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
        cmdbuf.beginRendering({
            .renderArea = {{0, 0}, {sw, sh}},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &half_att,
        });
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();

        const vk::ImageMemoryBarrier2 to_ro{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = h_img,
            .subresourceRange = one_range,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_ro});

        const vk::DescriptorImageInfo half_in{VK_NULL_HANDLE, h_view,
                                              vk::ImageLayout::eShaderReadOnlyOptimal};
        const std::array<vk::WriteDescriptorSet, 2> c_writes{{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &half_in},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampler,
             .pImageInfo = &samp_info},
        }};
        const vk::RenderingAttachmentInfo color_att{
            .imageView = dst_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, c_pipe);
        cmdbuf.setViewport(
            0, vk::Viewport{0.0f, 0.0f, static_cast<f32>(dw), static_cast<f32>(dh), 0.0f, 1.0f});
        cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, {dw, dh}});
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, c_lay, 0, c_writes);
        cmdbuf.beginRendering({
            .renderArea = {{0, 0}, {dw, dh}},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_att,
        });
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
    });

    scheduler.GetDynamicState().Invalidate();
    scheduler.BumpDescriptorStateEpoch();
    scheduler.BumpPushConstantsEpoch();
    dst_img.flags =
        (dst_img.flags | VideoCore::ImageFlagBits::GpuModified) &
        ~VideoCore::ImageFlagBits::CpuUploadedTex;
    dst_img.gpu_write_tick = scheduler.CurrentTick();

    if (!logged_active) {
        logged_active = true;
        std::printf("LightShaftHLE: Pack #6 half-res FP16 graphics active (%ux%u -> %ux%u, N=%d, "
                    "BB_LIGHTSHAFT_HLE=0 to disable)\n",
                    sw, sh, dw, dh, num_samples);
    }
    return true;
}

} // namespace Vulkan

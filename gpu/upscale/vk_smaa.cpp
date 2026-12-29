// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "upscale/vk_smaa.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <span>

#include <vk_mem_alloc.h>

#include "bbgpu/shaders/fxaa_comp.h"
#include "bbgpu/shaders/fxaa_hdr_comp.h"
#include "bbgpu/shaders/smaa_blend_comp.h"
#include "bbgpu/shaders/smaa_blend_hdr_comp.h"
#include "bbgpu/shaders/smaa_edges_comp.h"
#include "bbgpu/shaders/smaa_edges_hdr_comp.h"
#include "bbgpu/shaders/smaa_resolve_comp.h"
#include "bbgpu/shaders/smaa_resolve_hdr_comp.h"
#include "bbgpu/shaders/smaa_weights_comp.h"
#include "render/scheduler.h"
#include "third_party/smaa/AreaTex.h"
#include "third_party/smaa/SearchTex.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

struct PushConstants {
    std::array<float, 4> metrics;
    std::array<float, 4> subsample;
};

void Barrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout old_layout,
             vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
             vk::ImageLayout new_layout = vk::ImageLayout::eGeneral) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .image = image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

} // namespace

Smaa::Smaa(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const auto device = instance.GetDevice();
    const auto sampler = [&](vk::Filter filter) {
        return Check(device.createSamplerUnique({
            .magFilter = filter,
            .minFilter = filter,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = 0.0f,
        }));
    };
    linear_sampler = sampler(vk::Filter::eLinear);
    point_sampler = sampler(vk::Filter::eNearest);
    // 0: the pass's input, 1: its output, 2: the area texture / weights / previous history,
    // 3: the search texture or motion texture (point sampled).
    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings = {{
        {.binding = 0,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &*linear_sampler},
        {.binding = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 2,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &*linear_sampler},
        {.binding = 3,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute,
         .pImmutableSamplers = &*point_sampler},
    }};
    desc_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                      .offset = 0,
                                      .size = sizeof(PushConstants)};
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto create = [&](std::span<const u32> code) {
        const auto module = CompileSPV(code, device);
        auto result = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *pipeline_layout,
                }));
        device.destroyShaderModule(module);
        return result;
    };
    edges_pipeline = create(SMAA_EDGES_COMP);
    edges_hdr_pipeline = create(SMAA_EDGES_HDR_COMP);
    weights_pipeline = create(SMAA_WEIGHTS_COMP);
    blend_pipeline = create(SMAA_BLEND_COMP);
    blend_hdr_pipeline = create(SMAA_BLEND_HDR_COMP);
    resolve_pipeline = create(SMAA_RESOLVE_COMP);
    resolve_hdr_pipeline = create(SMAA_RESOLVE_HDR_COMP);
    fxaa_pipeline = create(FXAA_COMP);
    fxaa_hdr_pipeline = create(FXAA_HDR_COMP);
}

Smaa::~Smaa() = default;

bool Smaa::EnsureImages(u32 width, u32 height, bool temporal, bool fxaa_only) {
    const bool size_changed = !output_image || width != image_width || height != image_height;
    const bool need_smaa = !fxaa_only && (!edges_image || !weights_image);
    const bool need_temporal =
        !fxaa_only && temporal && (!motion_image || !history_images[0] || !history_images[1]);
    if (!size_changed && !need_smaa && !need_temporal) {
        return true;
    }
    const auto device = instance.GetDevice();
    const auto make = [&](VideoCore::HostImage& image, vk::UniqueImageView& view,
                          vk::Format format, vk::ImageUsageFlags extra) {
        image = VideoCore::HostImage(device, instance.GetAllocator());
        image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | extra,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = vk::Image(image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = ColorRange,
        }));
    };
    if (size_changed) {
        // Submitted passes may still use the old images: they go once the GPU is past them.
        scheduler.DeferOperation([edges = std::move(edges_image), weights = std::move(weights_image),
                                  output = std::move(output_image), motion = std::move(motion_image),
                                  h0 = std::move(history_images[0]), h1 = std::move(history_images[1]),
                                  ev = std::move(edges_view), wv = std::move(weights_view),
                                  ov = std::move(output_view), mv = std::move(motion_view),
                                  hv0 = std::move(history_views[0]),
                                  hv1 = std::move(history_views[1])]() mutable {});
        make(output_image, output_view, vk::Format::eR8G8B8A8Unorm,
             vk::ImageUsageFlagBits::eTransferSrc);
        image_width = width;
        image_height = height;
        history_valid = false;
    }
    if (!fxaa_only && (!edges_image || !weights_image)) {
        make(edges_image, edges_view, vk::Format::eR8G8B8A8Unorm, {});
        make(weights_image, weights_view, vk::Format::eR8G8B8A8Unorm, {});
    }
    if (!fxaa_only && temporal && (!motion_image || !history_images[0] || !history_images[1])) {
        make(motion_image, motion_view, vk::Format::eR16G16Sfloat, {});
        for (u32 i = 0; i < 2; ++i) {
            make(history_images[i], history_views[i], vk::Format::eR8G8B8A8Unorm,
                 vk::ImageUsageFlagBits::eTransferSrc);
        }
        history_next = 0;
        history_valid = false;
    }
    if (fxaa_only) {
        return bool(output_image);
    }
    return bool(output_image) && bool(edges_image) && bool(weights_image) &&
           (!temporal || (bool(motion_image) && bool(history_images[0])));
}

bool Smaa::PrepareMotion(u32 width, u32 height) {
    if (width == 0 || height == 0 || !EnsureImages(width, height, true)) {
        return false;
    }
    scheduler.Record([motion = vk::Image(motion_image)](vk::CommandBuffer cmdbuf) {
        Barrier(cmdbuf, motion, vk::ImageLayout::eUndefined,
                vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eNone,
                vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite);
    });
    return true;
}

void Smaa::UploadLookupTextures() {
    const auto device = instance.GetDevice();
    const auto make = [&](VideoCore::HostImage& image, vk::UniqueImageView& view, vk::Format format,
                          u32 width, u32 height) {
        image = VideoCore::HostImage(device, instance.GetAllocator());
        image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = vk::Image(image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = ColorRange,
        }));
    };
    make(area_image, area_view, vk::Format::eR8G8Unorm, AREATEX_WIDTH, AREATEX_HEIGHT);
    make(search_image, search_view, vk::Format::eR8Unorm, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT);

    // Both in one host buffer: the area texture, then the search texture.
    constexpr VkDeviceSize area_bytes = sizeof(areaTexBytes);
    constexpr VkDeviceSize total = area_bytes + sizeof(searchTexBytes);
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = total,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                        &info) != VK_SUCCESS) {
        return;
    }
    std::memcpy(info.pMappedData, areaTexBytes, area_bytes);
    std::memcpy(static_cast<u8*>(info.pMappedData) + area_bytes, searchTexBytes,
                sizeof(searchTexBytes));
    vmaFlushAllocation(instance.GetAllocator(), allocation, 0, VK_WHOLE_SIZE);
    scheduler.RecordCrumb({.name = "SMAA lookup textures"},
                          [buffer = vk::Buffer(buffer), area = vk::Image(area_image),
                           search = vk::Image(search_image)](vk::CommandBuffer cmdbuf) {
        constexpr auto none = vk::PipelineStageFlagBits2::eNone;
        for (const vk::Image image : {area, search}) {
            Barrier(cmdbuf, image, vk::ImageLayout::eUndefined, none, {},
                    vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite,
                    vk::ImageLayout::eTransferDstOptimal);
        }
        const vk::BufferImageCopy area_copy{
            .bufferOffset = 0,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {AREATEX_WIDTH, AREATEX_HEIGHT, 1},
        };
        const vk::BufferImageCopy search_copy{
            .bufferOffset = area_bytes,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1},
        };
        cmdbuf.copyBufferToImage(buffer, area, vk::ImageLayout::eTransferDstOptimal, area_copy);
        cmdbuf.copyBufferToImage(buffer, search, vk::ImageLayout::eTransferDstOptimal, search_copy);
        for (const vk::Image image : {area, search}) {
            Barrier(cmdbuf, image, vk::ImageLayout::eTransferDstOptimal,
                    vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead,
                    vk::ImageLayout::eShaderReadOnlyOptimal);
        }
    });
    scheduler.DeferOperation([allocator = instance.GetAllocator(), buffer, allocation] {
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
    uploaded = true;
}

bool Smaa::Record(vk::ImageView color_view, vk::ImageLayout color_layout, u32 width,
                  u32 height, bool temporal, bool reset_history, u32 subsample_phase) {
    if (!color_view || width == 0 || height == 0 || !EnsureImages(width, height, temporal)) {
        return false;
    }
    if (!uploaded) {
        UploadLookupTextures();
        if (!uploaded) {
            return false;
        }
    }
    const int mode_id = temporal ? 2 : 1;
    if (last_reported_mode != mode_id) {
        last_reported_mode = mode_id;
        if (!temporal) {
            history_valid = false;
        }
        std::printf("SMAA: on (%s, ultra preset), %ux%u\n", temporal ? "T2x" : "1x", width, height);
    }
    const std::array<float, 4> metrics{1.0f / float(width), 1.0f / float(height), float(width),
                                       float(height)};
    // Synchronize SMAA T2x diagonal AreaTex subsampleIndices with the exact 2-phase RGSS viewport
    // jitter applied to this frame's G-Buffer (phase 1 -> (1,1,1,0), phase 2 -> (2,2,2,0),
    // unjittered -> (0,0,0,0)).
    const float sub_idx =
        (temporal && (subsample_phase == 1u || subsample_phase == 2u)) ? float(subsample_phase) : 0.0f;
    const std::array<float, 4> weights_sub{sub_idx, sub_idx, sub_idx, 0.0f};
    const bool do_reset = reset_history || !history_valid;
    const u32 cur_hist = history_next;
    const u32 prev_hist = 1u - history_next;
    if (temporal) {
        history_next = prev_hist;
        history_valid = true;
        last_output = vk::Image(history_images[cur_hist]);
        last_output_view = *history_views[cur_hist];
    } else {
        last_output = vk::Image(output_image);
        last_output_view = *output_view;
    }

    const vk::Image hist_cur_img = temporal ? vk::Image(history_images[cur_hist]) : vk::Image{};
    const vk::Image hist_prev_img = temporal ? vk::Image(history_images[prev_hist]) : vk::Image{};
    const vk::ImageView hist_cur_view = temporal ? *history_views[cur_hist] : vk::ImageView{};
    const vk::ImageView hist_prev_view = temporal ? *history_views[prev_hist] : vk::ImageView{};
    const vk::Image motion_img = temporal ? vk::Image(motion_image) : vk::Image{};
    const vk::ImageView motion_v = temporal ? *motion_view : vk::ImageView{};

    scheduler.RecordCrumb(
        {.name = temporal ? "SMAA T2x" : "SMAA 1x"},
        [metrics, weights_sub, temporal, do_reset, color_view, color_layout,
         edges = vk::Image(edges_image), edges_view = *edges_view,
         weights = vk::Image(weights_image), weights_view = *weights_view,
         output = vk::Image(output_image), output_view = *output_view,
         area_view = *area_view, search_view = *search_view,
         hist_cur_img, hist_prev_img, hist_cur_view, hist_prev_view, motion_img, motion_v,
         edges_pipeline = *edges_pipeline, weights_pipeline = *weights_pipeline,
         blend_pipeline = *blend_pipeline, resolve_pipeline = *resolve_pipeline,
         layout = *pipeline_layout](vk::CommandBuffer cmdbuf) {
            const auto push = [&](vk::ImageView input, vk::ImageLayout input_layout,
                                  vk::ImageView storage, vk::ImageView second,
                                  vk::ImageLayout second_layout, vk::ImageView third,
                                  vk::ImageLayout third_layout,
                                  const std::array<float, 4>& sub) {
                const vk::DescriptorImageInfo infos[4] = {
                    {.imageView = input, .imageLayout = input_layout},
                    {.imageView = storage, .imageLayout = vk::ImageLayout::eGeneral},
                    {.imageView = second, .imageLayout = second_layout},
                    {.imageView = third, .imageLayout = third_layout},
                };
                std::array<vk::WriteDescriptorSet, 4> writes{};
                u32 count = 0;
                for (u32 i = 0; i < 4; ++i) {
                    if (!infos[i].imageView) {
                        continue;
                    }
                    writes[count++] = {.dstBinding = i,
                                       .descriptorCount = 1,
                                       .descriptorType = i == 1
                                           ? vk::DescriptorType::eStorageImage
                                           : vk::DescriptorType::eCombinedImageSampler,
                                       .pImageInfo = &infos[i]};
                }
                const PushConstants constants{metrics, sub};
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0,
                                            std::span(writes.data(), count));
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(constants), &constants);
                cmdbuf.dispatch((u32(metrics[2]) + 7) / 8, (u32(metrics[3]) + 7) / 8, 1);
            };
            constexpr auto compute = vk::PipelineStageFlagBits2::eComputeShader;
            constexpr auto comp_xfer =
                vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eTransfer;
            constexpr auto none = vk::AccessFlagBits2::eNone;
            constexpr auto out_read =
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead;
            constexpr auto write = vk::AccessFlagBits2::eShaderStorageWrite;
            constexpr auto read = vk::AccessFlagBits2::eShaderSampledRead;
            constexpr std::array<float, 4> zero_sub{0.0f, 0.0f, 0.0f, 0.0f};
            // Every pass rewrites its whole image: the old contents go.
            Barrier(cmdbuf, edges, vk::ImageLayout::eUndefined, compute, none, compute, write);
            Barrier(cmdbuf, weights, vk::ImageLayout::eUndefined, compute, none, compute, write);
            Barrier(cmdbuf, output, vk::ImageLayout::eUndefined, comp_xfer, none, compute, write);
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, edges_pipeline);
            push(color_view, color_layout, edges_view, {}, vk::ImageLayout::eGeneral, {},
                 vk::ImageLayout::eShaderReadOnlyOptimal, zero_sub);
            Barrier(cmdbuf, edges, vk::ImageLayout::eGeneral, compute, write, compute, read);
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, weights_pipeline);
            push(edges_view, vk::ImageLayout::eGeneral, weights_view, area_view,
                 vk::ImageLayout::eShaderReadOnlyOptimal, search_view,
                 vk::ImageLayout::eShaderReadOnlyOptimal, weights_sub);
            Barrier(cmdbuf, weights, vk::ImageLayout::eGeneral, compute, write, compute, read);
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, blend_pipeline);
            push(color_view, color_layout, output_view, weights_view, vk::ImageLayout::eGeneral,
                 {}, vk::ImageLayout::eShaderReadOnlyOptimal, zero_sub);
            if (!temporal) {
                Barrier(cmdbuf, output, vk::ImageLayout::eGeneral, compute, write, comp_xfer,
                        out_read);
                return;
            }
            Barrier(cmdbuf, output, vk::ImageLayout::eGeneral, compute, write, compute, read);
            Barrier(cmdbuf, motion_img, vk::ImageLayout::eGeneral, compute,
                    vk::AccessFlagBits2::eShaderWrite, compute, read);
            Barrier(cmdbuf, hist_cur_img, vk::ImageLayout::eUndefined, comp_xfer, none, compute,
                    write);
            Barrier(cmdbuf, hist_prev_img,
                    do_reset ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral, comp_xfer,
                    none, compute, read);
            const std::array<float, 4> resolve_sub{do_reset ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, resolve_pipeline);
            push(output_view, vk::ImageLayout::eGeneral, hist_cur_view, hist_prev_view,
                 vk::ImageLayout::eGeneral, motion_v, vk::ImageLayout::eGeneral, resolve_sub);
            Barrier(cmdbuf, hist_cur_img, vk::ImageLayout::eGeneral, compute, write, comp_xfer,
                    out_read);
        });
    scheduler.BumpDescriptorStateEpoch();
    return true;
}

bool Smaa::RecordFxaa(vk::ImageView color_view, vk::ImageLayout color_layout, u32 width,
                      u32 height) {
    if (!color_view || width == 0 || height == 0 ||
        !EnsureImages(width, height, /*temporal=*/false, /*fxaa_only=*/true)) {
        return false;
    }
    if (last_reported_mode != 3) {
        last_reported_mode = 3;
        history_valid = false;
        std::printf("FXAA: on (3.11 high quality, native Vulkan), %ux%u\n", width, height);
    }
    const std::array<float, 4> metrics{1.0f / float(width), 1.0f / float(height), float(width),
                                       float(height)};
    // FXAA 3.11 Quality defaults: subpix=0.75, edge_threshold=0.125, edge_threshold_min=0.0625.
    const std::array<float, 4> params{0.75f, 0.125f, 0.0625f, 0.0f};
    last_output = vk::Image(output_image);
    last_output_view = *output_view;

    scheduler.RecordCrumb(
        {.name = "FXAA 3.11"},
        [metrics, params, color_view, color_layout, output = vk::Image(output_image),
         output_view = *output_view, pipeline = *fxaa_pipeline,
         layout = *pipeline_layout](vk::CommandBuffer cmdbuf) {
            constexpr auto compute = vk::PipelineStageFlagBits2::eComputeShader;
            constexpr auto comp_xfer =
                vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eTransfer;
            constexpr auto none = vk::AccessFlagBits2::eNone;
            constexpr auto out_read =
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead;
            constexpr auto write = vk::AccessFlagBits2::eShaderStorageWrite;

            Barrier(cmdbuf, output, vk::ImageLayout::eUndefined, comp_xfer, none, compute, write);
            const std::array<vk::DescriptorImageInfo, 2> infos{{
                {.imageView = color_view, .imageLayout = color_layout},
                {.imageView = output_view, .imageLayout = vk::ImageLayout::eGeneral},
            }};
            const std::array<vk::WriteDescriptorSet, 2> writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                 .pImageInfo = &infos[0]},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &infos[1]},
            }};
            const PushConstants constants{metrics, params};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(constants),
                                 &constants);
            cmdbuf.dispatch((u32(metrics[2]) + 7) / 8, (u32(metrics[3]) + 7) / 8, 1);
            Barrier(cmdbuf, output, vk::ImageLayout::eGeneral, compute, write, comp_xfer,
                    out_read);
        });
    scheduler.BumpDescriptorStateEpoch();
    return true;
}

bool Smaa::EnsureHdrImages(u32 width, u32 height, bool temporal, bool fxaa_only) {
    const bool size_changed =
        !hdr_output_image || width != hdr_image_width || height != hdr_image_height;
    const bool need_smaa = !fxaa_only && (!hdr_edges_image || !hdr_weights_image);
    const bool need_temporal =
        !fxaa_only && temporal && (!hdr_history_images[0] || !hdr_history_images[1]);
    if (!size_changed && !need_smaa && !need_temporal) {
        return true;
    }
    const auto device = instance.GetDevice();
    const auto make = [&](VideoCore::HostImage& image, vk::UniqueImageView& view,
                          vk::Format format) {
        image = VideoCore::HostImage(device, instance.GetAllocator());
        image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = vk::Image(image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = ColorRange,
        }));
    };
    if (size_changed) {
        scheduler.DeferOperation(
            [edges = std::move(hdr_edges_image), weights = std::move(hdr_weights_image),
             output = std::move(hdr_output_image), h0 = std::move(hdr_history_images[0]),
             h1 = std::move(hdr_history_images[1]), ev = std::move(hdr_edges_view),
             wv = std::move(hdr_weights_view), ov = std::move(hdr_output_view),
             hv0 = std::move(hdr_history_views[0]),
             hv1 = std::move(hdr_history_views[1])]() mutable {});
        make(hdr_output_image, hdr_output_view, vk::Format::eR16G16B16A16Sfloat);
        hdr_image_width = width;
        hdr_image_height = height;
        hdr_history_valid = false;
    }
    if (!fxaa_only && (!hdr_edges_image || !hdr_weights_image)) {
        make(hdr_edges_image, hdr_edges_view, vk::Format::eR8G8B8A8Unorm);
        make(hdr_weights_image, hdr_weights_view, vk::Format::eR8G8B8A8Unorm);
    }
    if (!fxaa_only && temporal && (!hdr_history_images[0] || !hdr_history_images[1])) {
        for (u32 i = 0; i < 2; ++i) {
            make(hdr_history_images[i], hdr_history_views[i], vk::Format::eR16G16B16A16Sfloat);
        }
        hdr_history_next = 0;
        hdr_history_valid = false;
    }
    if (fxaa_only) {
        return bool(hdr_output_image);
    }
    return bool(hdr_output_image) && bool(hdr_edges_image) && bool(hdr_weights_image) &&
           (!temporal || (bool(hdr_history_images[0]) && bool(hdr_history_images[1])));
}

bool Smaa::RecordFxaaHdr(vk::ImageView hdr_view, vk::ImageLayout hdr_layout, u32 width,
                         u32 height) {
    if (!hdr_view || width == 0 || height == 0 ||
        !EnsureHdrImages(width, height, /*temporal=*/false, /*fxaa_only=*/true)) {
        return false;
    }
    hdr_history_valid = false;
    const std::array<float, 4> metrics{1.0f / float(width), 1.0f / float(height), float(width),
                                       float(height)};
    const std::array<float, 4> params{0.75f, 0.125f, 0.0625f, 0.0f};
    last_hdr_output_view = *hdr_output_view;

    scheduler.RecordCrumb(
        {.name = "FXAA 3.11 FP16 HDR"},
        [metrics, params, hdr_view, hdr_layout, output = vk::Image(hdr_output_image),
         output_view = *hdr_output_view, pipeline = *fxaa_hdr_pipeline,
         layout = *pipeline_layout](vk::CommandBuffer cmdbuf) {
            constexpr auto compute = vk::PipelineStageFlagBits2::eComputeShader;
            constexpr auto frag_comp = vk::PipelineStageFlagBits2::eFragmentShader |
                                       vk::PipelineStageFlagBits2::eComputeShader;
            constexpr auto none = vk::AccessFlagBits2::eNone;
            constexpr auto write = vk::AccessFlagBits2::eShaderStorageWrite;

            Barrier(cmdbuf, output, vk::ImageLayout::eUndefined, frag_comp, none, compute, write);
            const std::array<vk::DescriptorImageInfo, 2> infos{{
                {.imageView = hdr_view, .imageLayout = hdr_layout},
                {.imageView = output_view, .imageLayout = vk::ImageLayout::eGeneral},
            }};
            const std::array<vk::WriteDescriptorSet, 2> writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                 .pImageInfo = &infos[0]},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &infos[1]},
            }};
            const PushConstants constants{metrics, params};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(constants),
                                 &constants);
            cmdbuf.dispatch((u32(metrics[2]) + 7) / 8, (u32(metrics[3]) + 7) / 8, 1);
            Barrier(cmdbuf, output, vk::ImageLayout::eGeneral, compute, write, frag_comp,
                    vk::AccessFlagBits2::eShaderSampledRead,
                    vk::ImageLayout::eShaderReadOnlyOptimal);
        });
    scheduler.BumpDescriptorStateEpoch();
    return true;
}

bool Smaa::RecordHdr(vk::ImageView hdr_view, vk::ImageLayout hdr_layout, u32 width, u32 height,
                     bool temporal, bool reset_history, u32 subsample_phase,
                     vk::ImageView motion_v) {
    const bool use_temporal = temporal && static_cast<bool>(motion_v);
    if (!hdr_view || width == 0 || height == 0 ||
        !EnsureHdrImages(width, height, use_temporal, /*fxaa_only=*/false)) {
        return false;
    }
    if (!uploaded) {
        UploadLookupTextures();
        if (!uploaded) {
            return false;
        }
    }
    const std::array<float, 4> metrics{1.0f / float(width), 1.0f / float(height), float(width),
                                       float(height)};
    const float sub_idx =
        (use_temporal && (subsample_phase == 1u || subsample_phase == 2u)) ? float(subsample_phase)
                                                                           : 0.0f;
    const std::array<float, 4> weights_sub{sub_idx, sub_idx, sub_idx, 0.0f};
    const bool do_reset = reset_history || !hdr_history_valid;
    const u32 cur_hist = hdr_history_next;
    const u32 prev_hist = 1u - hdr_history_next;
    if (use_temporal) {
        hdr_history_next = prev_hist;
        hdr_history_valid = true;
        last_hdr_output_view = *hdr_history_views[cur_hist];
    } else {
        hdr_history_valid = false;
        last_hdr_output_view = *hdr_output_view;
    }

    const vk::Image hist_cur_img =
        use_temporal ? vk::Image(hdr_history_images[cur_hist]) : vk::Image{};
    const vk::Image hist_prev_img =
        use_temporal ? vk::Image(hdr_history_images[prev_hist]) : vk::Image{};
    const vk::ImageView hist_cur_view =
        use_temporal ? *hdr_history_views[cur_hist] : vk::ImageView{};
    const vk::ImageView hist_prev_view =
        use_temporal ? *hdr_history_views[prev_hist] : vk::ImageView{};

    scheduler.RecordCrumb(
        {.name = use_temporal ? "SMAA T2x FP16 HDR" : "SMAA 1x FP16 HDR"},
        [metrics, weights_sub, use_temporal, do_reset, hdr_view, hdr_layout,
         edges = vk::Image(hdr_edges_image), edges_view = *hdr_edges_view,
         weights = vk::Image(hdr_weights_image), weights_view = *hdr_weights_view,
         output = vk::Image(hdr_output_image), output_view = *hdr_output_view,
         area_view = *area_view, search_view = *search_view, hist_cur_img, hist_prev_img,
         hist_cur_view, hist_prev_view, motion_v, edges_pipeline = *edges_hdr_pipeline,
         weights_pipeline = *weights_pipeline, blend_pipeline = *blend_hdr_pipeline,
         resolve_pipeline = *resolve_hdr_pipeline,
         layout = *pipeline_layout](vk::CommandBuffer cmdbuf) {
            const auto push = [&](vk::ImageView input, vk::ImageLayout input_layout,
                                  vk::ImageView storage, vk::ImageView second,
                                  vk::ImageLayout second_layout, vk::ImageView third,
                                  vk::ImageLayout third_layout,
                                  const std::array<float, 4>& sub) {
                const vk::DescriptorImageInfo infos[4] = {
                    {.imageView = input, .imageLayout = input_layout},
                    {.imageView = storage, .imageLayout = vk::ImageLayout::eGeneral},
                    {.imageView = second, .imageLayout = second_layout},
                    {.imageView = third, .imageLayout = third_layout},
                };
                std::array<vk::WriteDescriptorSet, 4> writes{};
                u32 count = 0;
                for (u32 i = 0; i < 4; ++i) {
                    if (!infos[i].imageView) {
                        continue;
                    }
                    writes[count++] = {.dstBinding = i,
                                       .descriptorCount = 1,
                                       .descriptorType = i == 1
                                           ? vk::DescriptorType::eStorageImage
                                           : vk::DescriptorType::eCombinedImageSampler,
                                       .pImageInfo = &infos[i]};
                }
                const PushConstants constants{metrics, sub};
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0,
                                            std::span(writes.data(), count));
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(constants), &constants);
                cmdbuf.dispatch((u32(metrics[2]) + 7) / 8, (u32(metrics[3]) + 7) / 8, 1);
            };
            constexpr auto compute = vk::PipelineStageFlagBits2::eComputeShader;
            constexpr auto frag_comp = vk::PipelineStageFlagBits2::eFragmentShader |
                                       vk::PipelineStageFlagBits2::eComputeShader;
            constexpr auto none = vk::AccessFlagBits2::eNone;
            constexpr auto write = vk::AccessFlagBits2::eShaderStorageWrite;
            constexpr auto read = vk::AccessFlagBits2::eShaderSampledRead;
            constexpr std::array<float, 4> zero_sub{0.0f, 0.0f, 0.0f, 0.0f};

            Barrier(cmdbuf, edges, vk::ImageLayout::eUndefined, compute, none, compute, write);
            Barrier(cmdbuf, weights, vk::ImageLayout::eUndefined, compute, none, compute, write);
            Barrier(cmdbuf, output, vk::ImageLayout::eUndefined, frag_comp, none, compute, write);

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, edges_pipeline);
            push(hdr_view, hdr_layout, edges_view, {}, vk::ImageLayout::eGeneral, {},
                 vk::ImageLayout::eShaderReadOnlyOptimal, zero_sub);
            Barrier(cmdbuf, edges, vk::ImageLayout::eGeneral, compute, write, compute, read);

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, weights_pipeline);
            push(edges_view, vk::ImageLayout::eGeneral, weights_view, area_view,
                 vk::ImageLayout::eShaderReadOnlyOptimal, search_view,
                 vk::ImageLayout::eShaderReadOnlyOptimal, weights_sub);
            Barrier(cmdbuf, weights, vk::ImageLayout::eGeneral, compute, write, compute, read);

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, blend_pipeline);
            push(hdr_view, hdr_layout, output_view, weights_view, vk::ImageLayout::eGeneral, {},
                 vk::ImageLayout::eShaderReadOnlyOptimal, zero_sub);
            if (!use_temporal) {
                Barrier(cmdbuf, output, vk::ImageLayout::eGeneral, compute, write, frag_comp, read,
                        vk::ImageLayout::eShaderReadOnlyOptimal);
                return;
            }
            Barrier(cmdbuf, output, vk::ImageLayout::eGeneral, compute, write, compute, read);
            Barrier(cmdbuf, hist_cur_img, vk::ImageLayout::eUndefined, frag_comp, none, compute,
                    write);
            if (do_reset) {
                Barrier(cmdbuf, hist_prev_img, vk::ImageLayout::eUndefined, frag_comp, none,
                        compute, read, vk::ImageLayout::eShaderReadOnlyOptimal);
            }
            const std::array<float, 4> resolve_sub{do_reset ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, resolve_pipeline);
            push(output_view, vk::ImageLayout::eGeneral, hist_cur_view, hist_prev_view,
                 vk::ImageLayout::eShaderReadOnlyOptimal, motion_v, vk::ImageLayout::eGeneral,
                 resolve_sub);
            Barrier(cmdbuf, hist_cur_img, vk::ImageLayout::eGeneral, compute, write, frag_comp,
                    read, vk::ImageLayout::eShaderReadOnlyOptimal);
        });
    scheduler.BumpDescriptorStateEpoch();
    return true;
}

} // namespace Vulkan

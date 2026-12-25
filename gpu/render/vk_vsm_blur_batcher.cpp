// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_vsm_blur_batcher.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include <fmt/format.h>
#include <vk_mem_alloc.h>

#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_async_compute.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_toggles.h"
#include "textures/image.h"
#include "textures/image_view.h"
#include "textures/texture_cache.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

#include "bbgpu/shaders/vsm_blur_to_scratch_comp.h"

namespace Vulkan {

VsmBlurBatcher::VsmBlurBatcher(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                               VideoCore::TextureCache& texture_cache_,
                               AsyncComputeQueue* async_compute_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      texture_cache{texture_cache_}, async_compute{async_compute_} {
    if (Enabled()) {
        EnsurePipelines();
    }
}

VsmBlurBatcher::~VsmBlurBatcher() {
    runtime.SetAsyncImageAcquireHook(nullptr, nullptr);
    if (params_buf && params_alloc) {
        vmaDestroyBuffer(instance.GetAllocator(), static_cast<VkBuffer>(params_buf), params_alloc);
        params_buf = VK_NULL_HANDLE;
        params_alloc = nullptr;
    }
}

bool VsmBlurBatcher::Enabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_VSM_COMPUTE_BLUR");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

bool VsmBlurBatcher::AsyncEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ASYNC_VSM_BLUR");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

bool VsmBlurBatcher::ConflictsWithCopyBack(VideoCore::ImageId id, u32 mip,
                                           u32 layer) const noexcept {
    for (const auto& b : pending_blurs) {
        if (b.face_id == id && b.mip == mip && b.layer == layer) {
            return true;
        }
    }
    return false;
}

bool VsmBlurBatcher::ConflictsWithImage(VideoCore::ImageId id) const noexcept {
    for (const auto& b : pending_blurs) {
        if (b.face_id == id) {
            return true;
        }
    }
    return false;
}

void VsmBlurBatcher::EnsurePipelines() {
    if (pipelines_ready) {
        return;
    }
    const vk::Device device = instance.GetDevice();

    linear_clamp_sampler = Check<"vsm blur linear sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));

    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(PushConstants),
    };

    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
        {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
    }};
    scratch_set_layout = Check<"vsm blur scratch set layout">(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::DescriptorSetLayout set_l = *scratch_set_layout;
    scratch_pipe_layout = Check<"vsm blur scratch pipe layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &set_l,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pc_range,
    }));
    const vk::ShaderModule cs = CompileSPV(VSM_BLUR_TO_SCRATCH_COMP, device);
    ASSERT_MSG(cs, "vsm_blur_to_scratch.comp failed to compile");
    scratch_pipeline = Check<"vsm blur scratch pipeline">(device.createComputePipelineUnique(
        {}, {
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = cs,
                          .pName = "main"},
                .layout = *scratch_pipe_layout,
            }));
    SetObjectName(device, *scratch_pipeline, "vsm blur single wave");
    device.destroyShaderModule(cs);

    pipelines_ready = true;
}

void VsmBlurBatcher::EnsureScratchPool() {
    if (scratch_ready) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    scratch_pool = VideoCore::HostImage(device, instance.GetAllocator());
    const bool share_async = async_compute && async_compute->Available();
    const std::array<u32, 2> share_families{
        instance.GetGraphicsQueueFamilyIndex(),
        share_async ? async_compute->QueueFamilyIndex() : instance.GetGraphicsQueueFamilyIndex(),
    };
    scratch_pool.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16Sfloat,
        .extent = {kScratchDim, kScratchDim, 1u},
        .mipLevels = 1u,
        .arrayLayers = kMaxScratchSlices,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc,
        .sharingMode = share_async ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = share_async ? 2u : 0u,
        .pQueueFamilyIndices = share_async ? share_families.data() : nullptr,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(device, vk::Image(scratch_pool), "vsm blur scratch pool 256x256x64");

    for (u32 i = 0; i < kMaxScratchSlices; ++i) {
        scratch_slice_views[i] = Check<"vsm blur scratch slice view">(device.createImageViewUnique({
            .image = vk::Image(scratch_pool),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, i, 1u},
        }));
    }

    const vk::ImageMemoryBarrier2 init_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = vk::Image(scratch_pool),
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, kMaxScratchSlices},
    };
    scheduler.EndRendering();
    scheduler.Record([init_barrier](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &init_barrier});
    });

    scratch_ready = true;
}

void VsmBlurBatcher::EnsureParamsBuffer() {
    if (params_ready) {
        return;
    }
    const bool share_async = async_compute && async_compute->Available();
    const std::array<u32, 2> share_families{
        instance.GetGraphicsQueueFamilyIndex(),
        share_async ? async_compute->QueueFamilyIndex() : instance.GetGraphicsQueueFamilyIndex(),
    };
    const vk::BufferCreateInfo bci{
        .size = u64(kMaxScratchSlices) * kParamSlotStride,
        .usage = vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eStorageBuffer,
        .sharingMode = share_async ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = share_async ? 2u : 0u,
        .pQueueFamilyIndices = share_async ? share_families.data() : nullptr,
    };
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkBuffer raw_buf = VK_NULL_HANDLE;
    const VkResult res = vmaCreateBuffer(instance.GetAllocator(),
                                         reinterpret_cast<const VkBufferCreateInfo*>(&bci), &aci,
                                         &raw_buf, &params_alloc, nullptr);
    ASSERT_MSG(res == VK_SUCCESS, "vsm blur params buffer creation failed");
    params_buf = vk::Buffer(raw_buf);
    SetObjectName(instance.GetDevice(), params_buf, "vsm blur params snapshot 32KiB");
    params_ready = true;
}

bool VsmBlurBatcher::TryConsumeDeferredAndBlur(VideoCore::ImageId cb0_id, u32 cb0_mip,
                                               u32 cb0_layer, VAddr cb0_addr, VAddr fs_img0_addr,
                                               const vk::DescriptorBufferInfo& ssbo1,
                                               const vk::DescriptorBufferInfo& ssbo2, u32 d0_dw,
                                               u32 d1_dw, bool ssbo1_immutable,
                                               bool ssbo2_immutable) {
    if (!deferred_copy.valid || !cb0_id || !ssbo1.buffer || !ssbo2.buffer ||
        !IsSupportedDim(deferred_copy.dim)) {
        return false;
    }
    auto& src_copy_img = texture_cache.GetImage(deferred_copy.src_id);
    auto& dst_copy_img = texture_cache.GetImage(deferred_copy.dst_id);
    auto& face_img = texture_cache.GetImage(cb0_id);

    const bool dst_matches =
        fs_img0_addr != 0 &&
        (dst_copy_img.info.guest_address == fs_img0_addr ||
         deferred_copy.args.dst_va == fs_img0_addr ||
         deferred_copy.dst_tsharp_addr == fs_img0_addr);
    const bool src_matches =
        (deferred_copy.src_id == cb0_id && deferred_copy.src_mip == cb0_mip &&
         deferred_copy.src_layer == cb0_layer) ||
        (src_copy_img.GetImage() == face_img.GetImage() && deferred_copy.src_mip == cb0_mip &&
         deferred_copy.src_layer == cb0_layer) ||
        (cb0_addr != 0 &&
         (deferred_copy.src_tsharp_addr == cb0_addr || deferred_copy.args.src_va == cb0_addr) &&
         deferred_copy.src_mip == cb0_mip && deferred_copy.src_layer == cb0_layer);

    if (!src_matches || !dst_matches) {
        return false;
    }
    if (face_img.info.pixel_format != vk::Format::eR16G16Sfloat ||
        face_img.info.num_samples != 1u || face_img.info.props.is_depth ||
        face_img.info.props.is_block) {
        return false;
    }

    const u32 dim = deferred_copy.dim;
    // Cancel the deferred `Copy(F[slice] -> S)` completely!
    deferred_copy = {};

    if (pending_blurs.size() >= kMaxScratchSlices ||
        ConflictsWithCopyBack(cb0_id, cb0_mip, cb0_layer)) {
        FlushCopyBacks(false);
    }
    if (HasInFlightAsync() && (!ssbo1_immutable || !ssbo2_immutable)) {
        AcquireAsyncOnGraphics();
    }

    const u32 slot = static_cast<u32>(pending_blurs.size());
    vk::DescriptorBufferInfo use_ssbo1 = ssbo1;
    vk::DescriptorBufferInfo use_ssbo2 = ssbo2;
    u32 use_d0 = d0_dw;
    u32 use_d1 = d1_dw;

    if (!ssbo1_immutable || !ssbo2_immutable) {
        EnsureParamsBuffer();
        scheduler.EndRendering();
        const u64 slot_base = u64(slot) * kParamSlotStride;
        const vk::Buffer dst_p = params_buf;
        if (!ssbo1_immutable) {
            const vk::BufferCopy c1{
                .srcOffset = ssbo1.offset + u64(d0_dw) * 4u,
                .dstOffset = slot_base,
                .size = 208u, // 13 * vec4
            };
            scheduler.Record([src = ssbo1.buffer, dst_p, c1](vk::CommandBuffer cmdbuf) {
                cmdbuf.copyBuffer(src, dst_p, 1u, &c1);
            });
            use_ssbo1 = vk::DescriptorBufferInfo{dst_p, slot_base, 208u};
            use_d0 = 0u;
        }
        if (!ssbo2_immutable) {
            const vk::BufferCopy c2{
                .srcOffset = ssbo2.offset + u64(d1_dw) * 4u,
                .dstOffset = slot_base + 256u,
                .size = 32u, // scale at dwords 4..5
            };
            scheduler.Record([src = ssbo2.buffer, dst_p, c2](vk::CommandBuffer cmdbuf) {
                cmdbuf.copyBuffer(src, dst_p, 1u, &c2);
            });
            use_ssbo2 = vk::DescriptorBufferInfo{dst_p, slot_base + 256u, 32u};
            use_d1 = 0u;
        }
        used_params_this_wave = true;
    }

    pending_blurs.push_back({
        .face_id = cb0_id,
        .mip = cb0_mip,
        .layer = cb0_layer,
        .dim = dim,
        .scratch_slot = slot,
        .ssbo1 = use_ssbo1,
        .ssbo2 = use_ssbo2,
        .d0_dw = use_d0,
        .d1_dw = use_d1,
    });

    if (!logged_first_use) {
        logged_first_use = true;
        std::printf("VsmBlurBatcher: Pack #4 v2 Single-Wave Compute active (imm1=%d imm2=%d, "
                    "BB_VSM_COMPUTE_BLUR=0 to disable)\n",
                    ssbo1_immutable ? 1 : 0, ssbo2_immutable ? 1 : 0);
    }
    return true;
}

void VsmBlurBatcher::OnRuntimeImageTransit(void* ctx, VideoCore::Image* image) {
    auto* self = static_cast<VsmBlurBatcher*>(ctx);
    if (!self || !image || self->in_flight_async_tick == 0u) {
        return;
    }
    const vk::Image target = image->GetImage();
    for (const vk::Image in_flight : self->in_flight_vk_images) {
        if (in_flight == target) {
            self->AcquireAsyncOnGraphics();
            return;
        }
    }
}

void VsmBlurBatcher::AcquireAsyncOnGraphics() {
    if (in_flight_async_tick == 0u) {
        return;
    }
    const u64 wait_tick = in_flight_async_tick;
    in_flight_async_tick = 0u;
    runtime.SetAsyncImageAcquireHook(nullptr, nullptr);

    auto faces = std::move(in_flight_faces);
    in_flight_faces.clear();
    in_flight_vk_images.clear();

    // Flush the overlapped Graphics work (2. G-Buffer + 3. SSAO) BEFORE attaching the async
    // compute wait, so G-Buffer and VSM Blur run concurrently on the GPU without serializing.
    scheduler.EndRendering();
    scheduler.Flush();

    scheduler.AddNextSubmitWait(
        async_compute->SemaphoreHandle(), wait_tick,
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader |
            vk::PipelineStageFlagBits::eTransfer);

    const u32 async_family = async_compute->QueueFamilyIndex();
    const u32 gfx_family = instance.GetGraphicsQueueFamilyIndex();
    constexpr vk::PipelineStageFlags2 dst_stage = vk::PipelineStageFlagBits2::eFragmentShader |
                                                  vk::PipelineStageFlagBits2::eComputeShader |
                                                  vk::PipelineStageFlagBits2::eTransfer;
    constexpr vk::AccessFlags2 dst_access =
        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead;

    boost::container::small_vector<vk::ImageMemoryBarrier2, kMaxScratchSlices> acq_bars;
    acq_bars.reserve(faces.size());
    const u64 cur_tick = scheduler.CurrentTick();
    for (const auto& f : faces) {
        acq_bars.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = async_family,
            .dstQueueFamilyIndex = gfx_family,
            .image = f.vk_image,
            .subresourceRange = {f.aspect, f.host_mip, 1u, f.layer, 1u},
        });
        auto& face_img = texture_cache.GetImage(f.face_id);
        face_img.SetSubresourceState(
            f.mip, f.layer,
            VideoCore::Image::State{
                .pl_stage = dst_stage,
                .access_mask = vk::AccessFlagBits2::eShaderRead,
                .layout = vk::ImageLayout::eShaderReadOnlyOptimal,
            });
        face_img.flags =
            (face_img.flags | VideoCore::ImageFlagBits::GpuModified) &
            ~VideoCore::ImageFlagBits::CpuUploadedTex;
        face_img.gpu_write_tick = cur_tick;
    }

    if (!acq_bars.empty()) {
        const auto recorded = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>{acq_bars});
        scheduler.Record([recorded](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = u32(recorded.size()),
                .pImageMemoryBarriers = recorded.data(),
            });
        });
    }
}

void VsmBlurBatcher::FlushCopyBacksAsync() {
    const u32 num_faces = static_cast<u32>(pending_blurs.size());
    EnsurePipelines();
    EnsureScratchPool();
    scheduler.EndRendering();
    runtime.FlushBarriers();

    const u32 gfx_family = instance.GetGraphicsQueueFamilyIndex();
    const u32 async_family = async_compute->QueueFamilyIndex();

    struct RecordedDispatch {
        vk::DescriptorBufferInfo ssbo1{};
        vk::DescriptorBufferInfo ssbo2{};
        vk::ImageView src_view{};
        vk::ImageView dst_view{};
        PushConstants pc{};
        u32 groups = 1u;
    };
    struct CopyGroup {
        vk::Image dst_vk{};
        boost::container::small_vector<vk::ImageCopy, 12> regions;
    };

    std::vector<RecordedDispatch> dispatches;
    std::vector<vk::ImageMemoryBarrier2> gfx_release_bars;
    std::vector<vk::ImageMemoryBarrier2> comp_acquire_bars;
    std::vector<vk::ImageMemoryBarrier2> comp_to_dst_bars;
    std::vector<vk::ImageMemoryBarrier2> comp_release_bars;
    dispatches.reserve(num_faces);
    gfx_release_bars.reserve(num_faces);
    comp_acquire_bars.reserve(num_faces);
    comp_to_dst_bars.reserve(num_faces + 1u);
    comp_release_bars.reserve(num_faces + 1u);

    in_flight_faces.clear();
    in_flight_vk_images.clear();

    for (const auto& b : pending_blurs) {
        auto& face_img = texture_cache.GetImage(b.face_id);
        const VideoCore::SubresourceRange range{
            .base = {b.mip, b.layer},
            .extent = {1u, 1u},
        };
        const u32 host_mip =
            b.mip >= face_img.host_mip_offset ? (b.mip - face_img.host_mip_offset) : 0u;
        const auto from = face_img.GetSubresourceState(b.mip, b.layer);
        const vk::Image face_vk = face_img.GetImage();

        vk::ImageMemoryBarrier2 rel{
            .srcStageMask = from.pl_stage,
            .srcAccessMask = from.access_mask,
            .dstStageMask = vk::PipelineStageFlagBits2::eNone,
            .dstAccessMask = vk::AccessFlagBits2::eNone,
            .oldLayout = from.layout,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = gfx_family,
            .dstQueueFamilyIndex = async_family,
            .image = face_vk,
            .subresourceRange = {face_img.aspect_mask, host_mip, 1u, b.layer, 1u},
        };
        gfx_release_bars.push_back(rel);

        vk::ImageMemoryBarrier2 acq = rel;
        acq.srcStageMask = vk::PipelineStageFlagBits2::eNone;
        acq.srcAccessMask = vk::AccessFlagBits2::eNone;
        acq.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader;
        acq.dstAccessMask = vk::AccessFlagBits2::eShaderRead;
        comp_acquire_bars.push_back(acq);

        comp_to_dst_bars.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = face_vk,
            .subresourceRange = {face_img.aspect_mask, host_mip, 1u, b.layer, 1u},
        });

        comp_release_bars.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eNone,
            .dstAccessMask = vk::AccessFlagBits2::eNone,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = async_family,
            .dstQueueFamilyIndex = gfx_family,
            .image = face_vk,
            .subresourceRange = {face_img.aspect_mask, host_mip, 1u, b.layer, 1u},
        });

        VideoCore::ImageViewInfo sampled_view_info{};
        sampled_view_info.type = Gcn::ImageType::Color2D;
        sampled_view_info.format = vk::Format::eR16G16Sfloat;
        sampled_view_info.range = range;
        sampled_view_info.is_storage = false;
        const vk::ImageView src_view = *face_img.FindView(sampled_view_info).image_view;
        dispatches.push_back({
            .ssbo1 = b.ssbo1,
            .ssbo2 = b.ssbo2,
            .src_view = src_view,
            .dst_view = *scratch_slice_views[b.scratch_slot],
            .pc = {b.dim, b.d0_dw, b.d1_dw, 0u},
            .groups = (b.dim + 15u) / 16u,
        });

        in_flight_faces.push_back({
            .face_id = b.face_id,
            .vk_image = face_vk,
            .aspect = face_img.aspect_mask,
            .mip = b.mip,
            .host_mip = host_mip,
            .layer = b.layer,
        });
        if (std::ranges::find(in_flight_vk_images, face_vk) == in_flight_vk_images.end()) {
            in_flight_vk_images.push_back(face_vk);
        }
    }

    // Sort by (face_id, mip, layer) so all 6 faces of each cubemap copy back in 1 vkCmdCopyImage.
    std::sort(pending_blurs.begin(), pending_blurs.end(),
              [](const PendingBlur& a, const PendingBlur& b) {
                  if (a.face_id.index != b.face_id.index) {
                      return a.face_id.index < b.face_id.index;
                  }
                  if (a.mip != b.mip) {
                      return a.mip < b.mip;
                  }
                  return a.layer < b.layer;
              });

    std::vector<CopyGroup> copy_groups;
    size_t i = 0;
    while (i < pending_blurs.size()) {
        const VideoCore::ImageId cur_id = pending_blurs[i].face_id;
        auto& dst_img = texture_cache.GetImage(cur_id);
        CopyGroup group{.dst_vk = dst_img.GetImage()};
        while (i < pending_blurs.size() && pending_blurs[i].face_id == cur_id) {
            const auto& b = pending_blurs[i];
            const u32 host_mip =
                b.mip >= dst_img.host_mip_offset ? (b.mip - dst_img.host_mip_offset) : 0u;
            group.regions.push_back(vk::ImageCopy{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, b.scratch_slot, 1u},
                .srcOffset = {0, 0, 0},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, host_mip, b.layer, 1u},
                .dstOffset = {0, 0, 0},
                .extent = {b.dim, b.dim, 1u},
            });
            ++i;
        }
        copy_groups.push_back(std::move(group));
    }

    const vk::Image scratch_vk = vk::Image(scratch_pool);
    comp_to_dst_bars.push_back(vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = scratch_vk,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, num_faces},
    });
    comp_release_bars.push_back(vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = scratch_vk,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, num_faces},
    });

    // Release VSM faces from Graphics -> Async Compute right at the end of Submit 1.
    const auto recorded_rel =
        scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>{gfx_release_bars});
    scheduler.Record([recorded_rel](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(recorded_rel.size()),
            .pImageMemoryBarriers = recorded_rel.data(),
        });
    });

    const vk::Pipeline pipe = *scratch_pipeline;
    const vk::PipelineLayout layout = *scratch_pipe_layout;
    const vk::Sampler samp = *linear_clamp_sampler;

    in_flight_async_tick = async_compute->FlushGraphicsAndSubmit(
        scheduler, vk::PipelineStageFlagBits2::eComputeShader,
        [pipe, layout, samp, scratch_vk,
         comp_acquire_bars = std::move(comp_acquire_bars),
         dispatches = std::move(dispatches),
         comp_to_dst_bars = std::move(comp_to_dst_bars),
         copy_groups = std::move(copy_groups),
         comp_release_bars = std::move(comp_release_bars)](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = u32(comp_acquire_bars.size()),
                .pImageMemoryBarriers = comp_acquire_bars.data(),
            });

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
            for (const auto& d : dispatches) {
                const vk::DescriptorImageInfo src_info{
                    .sampler = samp,
                    .imageView = d.src_view,
                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                };
                const vk::DescriptorImageInfo dst_info{
                    .imageView = d.dst_view,
                    .imageLayout = vk::ImageLayout::eGeneral,
                };
                const std::array<vk::WriteDescriptorSet, 4> writes{{
                    {.dstBinding = 0,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageBuffer,
                     .pBufferInfo = &d.ssbo1},
                    {.dstBinding = 1,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageBuffer,
                     .pBufferInfo = &d.ssbo2},
                    {.dstBinding = 2,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &src_info},
                    {.dstBinding = 3,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage,
                     .pImageInfo = &dst_info},
                }};
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(PushConstants), &d.pc);
                cmdbuf.dispatch(d.groups, d.groups, 1u);
            }

            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = u32(comp_to_dst_bars.size()),
                .pImageMemoryBarriers = comp_to_dst_bars.data(),
            });

            for (const auto& g : copy_groups) {
                cmdbuf.copyImage(scratch_vk, vk::ImageLayout::eGeneral, g.dst_vk,
                                 vk::ImageLayout::eTransferDstOptimal, u32(g.regions.size()),
                                 g.regions.data());
            }

            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = u32(comp_release_bars.size()),
                .pImageMemoryBarriers = comp_release_bars.data(),
            });
        });

    runtime.SetAsyncImageAcquireHook(&VsmBlurBatcher::OnRuntimeImageTransit, this);
    used_params_this_wave = false;
    pending_blurs.clear();
    BbStats::async_compute_vsm_waves.fetch_add(1u, std::memory_order_relaxed);

    if (!logged_first_async) {
        logged_first_async = true;
        std::printf("VsmBlurBatcher: Async Compute overlap active (%u faces behind G-Buffer, "
                    "BB_ASYNC_VSM_BLUR=0 to disable)\n",
                    num_faces);
    }
}

void VsmBlurBatcher::FlushCopyBacks(bool allow_async) {
    if (pending_blurs.empty()) {
        return;
    }
    if (HasInFlightAsync()) {
        AcquireAsyncOnGraphics();
    }
    if (allow_async && async_compute && async_compute->Available() && AsyncEnabled()) {
        u64 total_texels = 0;
        for (const auto& b : pending_blurs) {
            total_texels += u64(b.dim) * u64(b.dim);
        }
        // Offload multi-face waves (>= 2 faces) or >= 128x128 single faces (>= 8K texels) so
        // 32x32/64x64 multi-face interior/Cathedral batches overlap behind 2. G-Buffer while
        // single tiny 32x32/64x64 frames avoid an unnecessary extra submit split.
        if (pending_blurs.size() >= 2 || total_texels >= 8192ull) {
            FlushCopyBacksAsync();
            return;
        }
    }
    const u32 num_faces = static_cast<u32>(pending_blurs.size());
    EnsurePipelines();
    EnsureScratchPool();
    scheduler.EndRendering();

    // 1. Transition ALL queued cubemap slices ColorAttachment -> ShaderReadOnly in ONE batch flush.
    struct RecordedDispatch {
        vk::DescriptorBufferInfo ssbo1{};
        vk::DescriptorBufferInfo ssbo2{};
        vk::ImageView src_view{};
        vk::ImageView dst_view{};
        PushConstants pc{};
        u32 groups = 1u;
    };
    boost::container::small_vector<RecordedDispatch, kMaxScratchSlices> dispatches;
    dispatches.reserve(num_faces);

    for (const auto& b : pending_blurs) {
        auto& face_img = texture_cache.GetImage(b.face_id);
        const VideoCore::SubresourceRange range{
            .base = {b.mip, b.layer},
            .extent = {1u, 1u},
        };
        runtime.Transit(&face_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead, range);

        VideoCore::ImageViewInfo sampled_view_info{};
        sampled_view_info.type = Gcn::ImageType::Color2D;
        sampled_view_info.format = vk::Format::eR16G16Sfloat;
        sampled_view_info.range = range;
        sampled_view_info.is_storage = false;
        const vk::ImageView src_view = *face_img.FindView(sampled_view_info).image_view;
        dispatches.push_back({
            .ssbo1 = b.ssbo1,
            .ssbo2 = b.ssbo2,
            .src_view = src_view,
            .dst_view = *scratch_slice_views[b.scratch_slot],
            .pc = {b.dim, b.d0_dw, b.d1_dw, 0u},
            .groups = (b.dim + 15u) / 16u,
        });
    }
    runtime.FlushBarriers();

    if (used_params_this_wave) {
        const vk::BufferMemoryBarrier2 param_bar{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .buffer = params_buf,
            .offset = 0,
            .size = u64(num_faces) * kParamSlotStride,
        };
        scheduler.Record([param_bar](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1,
                                     .pBufferMemoryBarriers = &param_bar});
        });
    }

    // 2. ONE single Compute wave for ALL queued faces (1 Graphics->Compute switch, 1 pipeline bind,
    //    0 barriers between faces — all 32..256 faces run concurrently across all SMs!).
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_VsmAndPcf);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A71FE35ULL, [] {
            return std::string{"VsmBlurCompute: SingleWaveAllFaces [VULKAN-NATIVE]"};
        });
    }
    const vk::Pipeline pipe = *scratch_pipeline;
    const vk::PipelineLayout layout = *scratch_pipe_layout;
    const vk::Sampler samp = *linear_clamp_sampler;
    const auto rec_dispatches =
        scheduler.RecordData(std::span<const RecordedDispatch>{dispatches});
    scheduler.Record([pipe, layout, samp, rec_dispatches](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
        for (const auto& d : rec_dispatches) {
            const vk::DescriptorImageInfo src_info{
                .sampler = samp,
                .imageView = d.src_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo dst_info{
                .imageView = d.dst_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 4> writes{{
                {
                    .dstBinding = 0,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &d.ssbo1,
                },
                {
                    .dstBinding = 1,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &d.ssbo2,
                },
                {
                    .dstBinding = 2,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                    .pImageInfo = &src_info,
                },
                {
                    .dstBinding = 3,
                    .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageImage,
                    .pImageInfo = &dst_info,
                },
            }};
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(PushConstants),
                                 &d.pc);
            cmdbuf.dispatch(d.groups, d.groups, 1u);
        }
    });
    // Vulkan 1.3 §14.2.7: eCompute push constants are layout-incompatible with
    // AllGraphicsStageBits and disturb graphics push-constant banks on shared-bank GPUs.
    scheduler.BumpPushConstantsEpoch();

    // 3. Sort by (face_id, mip, layer) so all 6 faces of each cubemap copy back in 1 vkCmdCopyImage.
    std::sort(pending_blurs.begin(), pending_blurs.end(),
              [](const PendingBlur& a, const PendingBlur& b) {
                  if (a.face_id.index != b.face_id.index) {
                      return a.face_id.index < b.face_id.index;
                  }
                  if (a.mip != b.mip) {
                      return a.mip < b.mip;
                  }
                  return a.layer < b.layer;
              });

    for (const auto& b : pending_blurs) {
        auto& dst_img = texture_cache.GetImage(b.face_id);
        const VideoCore::SubresourceRange range{
            .base = {b.mip, b.layer},
            .extent = {1u, 1u},
        };
        runtime.Transit(&dst_img, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite,
                        range);
    }
    runtime.FlushBarriers();

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_VsmAndPcf);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A71FE34ULL, [] {
            return std::string{"VsmBlurCompute: GroupedCopyBack [VULKAN-NATIVE]"};
        });
    }

    const vk::Image scratch_vk = vk::Image(scratch_pool);
    const vk::ImageMemoryBarrier2 pre_copy{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = scratch_vk,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, num_faces},
    };
    scheduler.Record([pre_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pre_copy});
    });

    size_t i = 0;
    while (i < pending_blurs.size()) {
        const VideoCore::ImageId cur_id = pending_blurs[i].face_id;
        auto& dst_img = texture_cache.GetImage(cur_id);
        const vk::Image dst_vk = dst_img.GetImage();
        boost::container::small_vector<vk::ImageCopy, 12> regions;
        while (i < pending_blurs.size() && pending_blurs[i].face_id == cur_id) {
            const auto& b = pending_blurs[i];
            regions.push_back(vk::ImageCopy{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, b.scratch_slot, 1u},
                .srcOffset = {0, 0, 0},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, b.mip, b.layer, 1u},
                .dstOffset = {0, 0, 0},
                .extent = {b.dim, b.dim, 1u},
            });
            ++i;
        }
        const auto recorded_regions = scheduler.RecordData(std::span<const vk::ImageCopy>{regions});
        scheduler.Record([scratch_vk, dst_vk, recorded_regions](vk::CommandBuffer cmdbuf) {
            cmdbuf.copyImage(scratch_vk, vk::ImageLayout::eGeneral, dst_vk,
                             vk::ImageLayout::eTransferDstOptimal, u32(recorded_regions.size()),
                             recorded_regions.data());
        });
        dst_img.flags =
            (dst_img.flags | VideoCore::ImageFlagBits::GpuModified) &
            ~VideoCore::ImageFlagBits::CpuUploadedTex;
        dst_img.gpu_write_tick = scheduler.CurrentTick();
    }

    const vk::ImageMemoryBarrier2 post_copy{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = scratch_vk,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, num_faces},
    };
    scheduler.Record([post_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &post_copy});
    });

    if (used_params_this_wave) {
        const vk::BufferMemoryBarrier2 param_post{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .buffer = params_buf,
            .offset = 0,
            .size = u64(num_faces) * kParamSlotStride,
        };
        scheduler.Record([param_post](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1,
                                     .pBufferMemoryBarriers = &param_post});
        });
        used_params_this_wave = false;
    }

    pending_blurs.clear();
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_rt_restir_di.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/rt_restir_di_atrous_comp.h"
#include "bbgpu/shaders/rt_restir_di_composite_frag.h"
#include "bbgpu/shaders/rt_restir_di_initial_comp.h"
#include "bbgpu/shaders/rt_restir_di_initial_omm2_comp.h"
#include "bbgpu/shaders/rt_restir_di_spatial_comp.h"
#include "bbgpu/shaders/rt_restir_di_temporal_comp.h"
#include "common/logging/log.h"
#include "render/bindless_registry_types.h"
#include "render/pipeline_cache.h"
#include "render/rt_emissive_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "shim/bbport_guest_hooks.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

struct RtRestirDiGpuCounters {
    u32 traced_rays;
    u32 visible_rays;
    u32 confirm_rays;
    u32 emissive_wins;
    u32 btl_wins;
    u32 pad[3];
};
static_assert(sizeof(RtRestirDiGpuCounters) == 32u);

std::mutex g_rt_restir_di_stats_mu;
RtRestirDiStatsSnapshot g_rt_restir_di_stats{};

bool EnvBoolFalse(const char* name) noexcept {
    const char* v = std::getenv(name);
    return v && (v[0] == '0' || std::strcmp(v, "off") == 0 || std::strcmp(v, "false") == 0);
}

vk::ImageMemoryBarrier2 MakeImgBarrier(vk::Image image, vk::ImageLayout old_l,
                                       vk::ImageLayout new_l, vk::PipelineStageFlags2 dst_stage,
                                       vk::AccessFlags2 dst_access) noexcept {
    return vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask =
            vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_l,
        .newLayout = new_l,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    };
}

vk::UniqueShaderModule CreateShaderMod(vk::Device dev, const u32* words, size_t byte_size) {
    return Check<"create ReSTIR DI shader module">(dev.createShaderModuleUnique({
        .codeSize = byte_size,
        .pCode = words,
    }));
}

void MulRowMajor3x4(const std::array<float, 12>& a, const std::array<float, 12>& b,
                    float out0[4], float out1[4], float out2[4]) noexcept {
    float* rows[3] = {out0, out1, out2};
    for (u32 r = 0u; r < 3u; ++r) {
        for (u32 c = 0u; c < 3u; ++c) {
            rows[r][c] = a[r * 4u + 0u] * b[0u * 4u + c] + a[r * 4u + 1u] * b[1u * 4u + c] +
                         a[r * 4u + 2u] * b[2u * 4u + c];
        }
        rows[r][3] = a[r * 4u + 0u] * b[3u] + a[r * 4u + 1u] * b[7u] +
                     a[r * 4u + 2u] * b[11u] + a[r * 4u + 3u];
    }
}

u32 BytesPerPixel(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR32Uint:
    case vk::Format::eB10G11R11UfloatPack32:
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR32Sfloat:
        return 4u;
    case vk::Format::eR16G16B16A16Sfloat:
        return 8u;
    default:
        return 4u;
    }
}

} // namespace

VkRtRestirDiPass::VkRtRestirDiPass(const Instance& instance, Scheduler& scheduler,
                                   Runtime& runtime, VkRtAccelManager& rt_accel,
                                   VkRtEmissivePool& rt_emissive_pool, BindlessRegistry* bindless,
                                   PipelineCache* pipeline_cache)
    : instance_(instance), scheduler_(scheduler), runtime_(runtime), rt_accel_(rt_accel),
      rt_emissive_pool_(rt_emissive_pool), bindless_(bindless), pipeline_cache_(pipeline_cache) {
    hw_supported_ = rt_accel_.IsHardwareSupported();
    timestamp_period_ns_ = std::max<double>(
        1.0,
        static_cast<double>(instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod));
    stats_.hw_supported = hw_supported_;
    PublishStats();
}

VkRtRestirDiPass::~VkRtRestirDiPass() {
    ReleaseDisabledTargets(/*wait_idle=*/true);
}

bool VkRtRestirDiPass::IsHardwareSupported() const noexcept {
    return hw_supported_;
}

RtRestirDiStatsSnapshot VkRtRestirDiPass::SnapshotStatsGlobal() noexcept {
    std::scoped_lock lk{g_rt_restir_di_stats_mu};
    return g_rt_restir_di_stats;
}

void VkRtRestirDiPass::PublishStats() const noexcept {
    std::scoped_lock lk{g_rt_restir_di_stats_mu};
    g_rt_restir_di_stats = stats_;
}

void VkRtRestirDiPass::OnFrameStart() noexcept {
    ran_this_frame_ = false;
}

void VkRtRestirDiPass::ProcessFrameMaintenance() {
    const int mode = hw_supported_ ? BbSettings::EffectiveRtRestirDiMode() : 0;
    if (mode <= 0) {
        if (was_active_ || total_vram_bytes_ > 0u || !deferred_.empty()) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        }
        return;
    }
    PollCompletedTimings();
    DrainDeferredDeletions(/*force_all=*/false);
    PublishStats();
}

VkRtRestirDiPass::OwnedBuffer VkRtRestirDiPass::CreateOwnedBuffer(u64 size_bytes,
                                                                  vk::BufferUsageFlags usage,
                                                                  const char* debug_name,
                                                                  bool host_visible) {
    OwnedBuffer out{};
    const u64 sz = std::max<u64>(size_bytes, 64u);
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = sz;
    bci.usage = static_cast<VkBufferUsageFlags>(usage);
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (host_visible) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else {
        aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }

    VmaAllocationInfo ainfo{};
    const VkResult vr = vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle,
                                        &out.alloc, &ainfo);
    if (vr != VK_SUCCESS || !out.handle) {
        LOG_ERROR(Render_Vulkan, "[RtRestirDi] Failed to create buffer {} ({} B, vr={})",
                  debug_name ? debug_name : "buf", sz, static_cast<int>(vr));
        return {};
    }
    out.size_bytes = sz;
    out.mapped = host_visible ? ainfo.pMappedData : nullptr;
    if (host_visible) {
        VkMemoryPropertyFlags mflags = 0;
        vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mflags);
        out.is_coherent = (mflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    if (debug_name) {
        SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    }
    return out;
}

VkRtRestirDiPass::OwnedImage VkRtRestirDiPass::CreateOwnedImage(u32 width, u32 height,
                                                                vk::Format fmt,
                                                                const char* debug_name) {
    OwnedImage out{};
    const u32 w = std::max(width, 1u);
    const u32 h = std::max(height, 1u);
    const vk::ImageCreateInfo ci{
        .imageType = vk::ImageType::e2D,
        .format = fmt,
        .extent = {w, h, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                 vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const vk::Device dev = instance_.GetDevice();
    out.img = VideoCore::HostImage(dev, instance_.GetAllocator());
    out.img.Create(ci);
    if (!out.img.image) {
        return {};
    }
    if (debug_name) {
        SetObjectName(dev, out.img.image, debug_name);
    }
    out.view = Check<"create ReSTIR DI image view">(dev.createImageViewUnique({
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    out.layout = vk::ImageLayout::eUndefined;
    out.format = fmt;
    out.width = w;
    out.height = h;
    out.size_bytes = static_cast<u64>(w) * static_cast<u64>(h) * BytesPerPixel(fmt);
    return out;
}

void VkRtRestirDiPass::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle && b.alloc) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
    }
    b = {};
}

void VkRtRestirDiPass::DestroyOwnedImageNow(OwnedImage& im) noexcept {
    im.view.reset();
    if (im.img.image) {
        im.img.Destroy();
    }
    im = {};
}

void VkRtRestirDiPass::RetireImageDeferred(u64 retire_tick, OwnedImage& im) {
    if (!im.img.image) {
        im = {};
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.image = std::move(im);
    im = {};
    deferred_.push_back(std::move(item));
}

void VkRtRestirDiPass::RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b) {
    if (!b.handle) {
        b = {};
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.buffer = b;
    b = {};
    deferred_.push_back(std::move(item));
}

void VkRtRestirDiPass::DrainDeferredDeletions(bool force_all) {
    while (!deferred_.empty()) {
        auto& front = deferred_.front();
        if (!force_all && front.retire_tick != 0u && !scheduler_.IsFree(front.retire_tick)) {
            break;
        }
        DestroyOwnedImageNow(front.image);
        DestroyOwnedBufferNow(front.buffer);
        deferred_.pop_front();
    }
}

void VkRtRestirDiPass::ReleaseDisabledTargets(bool wait_idle) {
    if (!initialized_ && !pipes_ready_ && total_vram_bytes_ == 0u && deferred_.empty() &&
        !was_active_) {
        return;
    }
    if (wait_idle) {
        scheduler_.Finish();
    }
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());

    for (auto& rb : reservoir_buf_) {
        if (wait_idle) {
            DestroyOwnedBufferNow(rb);
        } else {
            RetireBufferDeferred(retire_tick, rb);
        }
    }
    for (auto& gb : gbuf_hist_) {
        if (wait_idle) {
            DestroyOwnedImageNow(gb);
        } else {
            RetireImageDeferred(retire_tick, gb);
        }
    }
    for (auto& dh : diff_hist_) {
        if (wait_idle) {
            DestroyOwnedImageNow(dh);
        } else {
            RetireImageDeferred(retire_tick, dh);
        }
    }
    for (auto& sh : spec_hist_) {
        if (wait_idle) {
            DestroyOwnedImageNow(sh);
        } else {
            RetireImageDeferred(retire_tick, sh);
        }
    }
    for (OwnedImage* im : {&diff_raw_, &spec_raw_, &diff_ping_, &spec_ping_}) {
        if (wait_idle) {
            DestroyOwnedImageNow(*im);
        } else {
            RetireImageDeferred(retire_tick, *im);
        }
    }
    for (auto& s : ring_) {
        const u64 st = std::max(retire_tick, s.last_used_tick);
        if (wait_idle) {
            DestroyOwnedBufferNow(s.ubo);
            DestroyOwnedBufferNow(s.stats_buf);
            s.timing_pool.reset();
            s.last_used_tick = 0u;
        } else {
            RetireBufferDeferred(st, s.ubo);
            RetireBufferDeferred(st, s.stats_buf);
        }
        s.timing_pending = false;
    }
    // CRITICAL: `s.ubo` and `s.stats_buf` were retired above in BOTH deferred and wait_idle modes,
    // so `initialized_` MUST ALWAYS reset to `false` so re-enabling ReSTIR DI reallocates them!
    initialized_ = false;

    if (wait_idle) {
        DestroyOwnedImageNow(dummy_rgba_img_);
        DestroyOwnedBufferNow(dummy_ssbo_);
        DestroyOwnedBufferNow(fallback_mat_buf_);
        DrainDeferredDeletions(/*force_all=*/true);
        comp_pipes_.clear();
        comp_fs_.reset();
        comp_vs_.reset();
        initial_pipe_.reset();
        spatial_pipe_.reset();
        temporal_pipe_.reset();
        atrous_pipe_.reset();
        initial_pipe_layout_.reset();
        spatial_pipe_layout_.reset();
        temporal_pipe_layout_.reset();
        atrous_pipe_layout_.reset();
        comp_pipe_layout_.reset();
        desc_pool_.reset();
        initial_set0_dsl_.reset();
        spatial_set0_dsl_.reset();
        temporal_set0_dsl_.reset();
        atrous_set0_dsl_.reset();
        comp_set0_dsl_.reset();
        empty_set1_dsl_.reset();
        fallback_set2_pool_.reset();
        fallback_set2_dsl_.reset();
        samp_point_.reset();
        samp_linear_.reset();
        empty_set1_ = VK_NULL_HANDLE;
        fallback_set2_ = VK_NULL_HANDLE;
        for (auto& s : ring_) {
            s.initial_set0 = VK_NULL_HANDLE;
            s.spatial_set0 = VK_NULL_HANDLE;
            s.temporal_set0 = VK_NULL_HANDLE;
            s.atrous_set0 = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
            s.comp_set0 = VK_NULL_HANDLE;
            s.debug_set0 = VK_NULL_HANDLE;
        }
        pipes_ready_ = false;
    } else {
        DrainDeferredDeletions(/*force_all=*/false);
    }

    full_w_ = 0u;
    full_h_ = 0u;
    half_w_ = 0u;
    half_h_ = 0u;
    targets_primed_ = false;
    has_prev_cam_ = false;
    prev_mode_ = 0;
    was_active_ = false;
    ran_this_frame_ = false;
    total_vram_bytes_ = 0u;

    stats_.active = false;
    stats_.mode = 0u;
    stats_.half_w = 0u;
    stats_.half_h = 0u;
    stats_.traced_rays = 0u;
    stats_.visible_rays = 0u;
    stats_.spatial_confirm_rays = 0u;
    stats_.emissive_wins = 0u;
    stats_.btl_wins = 0u;
    stats_.vram_bytes = 0u;
    stats_.ms_initial = 0.0f;
    stats_.ms_spatial = 0.0f;
    stats_.ms_temporal = 0.0f;
    stats_.ms_atrous = 0.0f;
    stats_.ms_composite = 0.0f;
    PublishStats();
}

bool VkRtRestirDiPass::EnsureFallbackResources() {
    const vk::Device dev = instance_.GetDevice();
    if (!dummy_ssbo_.handle) {
        dummy_ssbo_ = CreateOwnedBuffer(
            256u,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
            "RT:RestirDiDummySSBO", /*host_visible=*/true);
        if (!dummy_ssbo_.handle) {
            return false;
        }
        if (dummy_ssbo_.mapped) {
            std::memset(dummy_ssbo_.mapped, 0, 256u);
        }
    }
    if (!dummy_rgba_img_.img.image) {
        dummy_rgba_img_ = CreateOwnedImage(1u, 1u, vk::Format::eR8G8B8A8Unorm,
                                           "RT:RestirDiDummy1x1");
        if (!dummy_rgba_img_.img.image) {
            return false;
        }
        const vk::Image dimg = dummy_rgba_img_.img.image;
        scheduler_.Record([dimg](vk::CommandBuffer cmd) {
            const auto b0 = MakeImgBarrier(dimg, vk::ImageLayout::eUndefined,
                                           vk::ImageLayout::eTransferDstOptimal,
                                           vk::PipelineStageFlagBits2::eTransfer,
                                           vk::AccessFlagBits2::eTransferWrite);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b0});
            const vk::ClearColorValue clr{std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}};
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            cmd.clearColorImage(dimg, vk::ImageLayout::eTransferDstOptimal, &clr, 1u, &rng);
            const auto b1 = MakeImgBarrier(dimg, vk::ImageLayout::eTransferDstOptimal,
                                           vk::ImageLayout::eShaderReadOnlyOptimal,
                                           vk::PipelineStageFlagBits2::eAllCommands,
                                           vk::AccessFlagBits2::eShaderRead);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b1});
        });
        dummy_rgba_img_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    if (bindless_ && bindless_->IsAvailable()) {
        return true;
    }
    if (fallback_set2_) {
        return true;
    }
    const std::array<vk::DescriptorSetLayoutBinding, 3> fbs{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    fallback_set2_dsl_ = Check<"create ReSTIR DI fallback set2 DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(fbs.size()),
            .pBindings = fbs.data(),
        }));
    const std::array<vk::DescriptorPoolSize, 3> fps{{
        {vk::DescriptorType::eSampledImage, 1u},
        {vk::DescriptorType::eSampler, 1u},
        {vk::DescriptorType::eStorageBuffer, 1u},
    }};
    fallback_set2_pool_ = Check<"create ReSTIR DI fallback set2 pool">(
        dev.createDescriptorPoolUnique({
            .maxSets = 1u,
            .poolSizeCount = u32(fps.size()),
            .pPoolSizes = fps.data(),
        }));
    const vk::DescriptorSetLayout dsl = *fallback_set2_dsl_;
    fallback_set2_ = Check<"alloc ReSTIR DI fallback set2">(dev.allocateDescriptorSets({
        .descriptorPool = *fallback_set2_pool_,
        .descriptorSetCount = 1u,
        .pSetLayouts = &dsl,
    }))[0];

    fallback_mat_buf_ = CreateOwnedBuffer(
        sizeof(GpuMaterialEntry), vk::BufferUsageFlagBits::eStorageBuffer,
        "RT:RestirDiFallbackMat", /*host_visible=*/true);
    if (!fallback_mat_buf_.handle) {
        return false;
    }
    if (fallback_mat_buf_.mapped) {
        std::memset(fallback_mat_buf_.mapped, 0, sizeof(GpuMaterialEntry));
    }
    const vk::DescriptorImageInfo ti{VK_NULL_HANDLE, *dummy_rgba_img_.view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo si{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorBufferInfo mi{vk::Buffer{fallback_mat_buf_.handle}, 0u,
                                      sizeof(GpuMaterialEntry)};
    const std::array<vk::WriteDescriptorSet, 3> fw{{
        {.dstSet = fallback_set2_, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ti},
        {.dstSet = fallback_set2_, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &si},
        {.dstSet = fallback_set2_, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &mi},
    }};
    dev.updateDescriptorSets(fw, {});
    return true;
}

bool VkRtRestirDiPass::EnsurePipelines() {
    if (pipes_ready_) {
        return true;
    }
    if (init_failed_ || !hw_supported_) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();

    samp_point_ = Check<"create ReSTIR DI point sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));
    samp_linear_ = Check<"create ReSTIR DI linear sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));

    if (!EnsureFallbackResources()) {
        init_failed_ = true;
        return false;
    }

    const auto cs = vk::ShaderStageFlagBits::eCompute;
    const auto fs = vk::ShaderStageFlagBits::eFragment;

    // Pass 1: Initial RIS + Visibility + Temporal (20 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 20> init_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, cs},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {2u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampledImage, 1u, cs},
        {6u, vk::DescriptorType::eSampledImage, 1u, cs},
        {7u, vk::DescriptorType::eSampler, 1u, cs},
        {8u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {9u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {12u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {13u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {14u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {15u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {16u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {17u, vk::DescriptorType::eStorageImage, 1u, cs},
        {18u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {19u, vk::DescriptorType::eSampledImage, 1u, cs},
    }};
    initial_set0_dsl_ = Check<"create ReSTIR DI initial DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(init_b.size()),
            .pBindings = init_b.data(),
        }));

    // Pass 2: Spatial Reuse + Opaque Confirm Visibility + Demodulated PBR (11 bindings, set 0 only)
    const std::array<vk::DescriptorSetLayoutBinding, 11> spat_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, cs},
        {1u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampledImage, 1u, cs},
        {6u, vk::DescriptorType::eSampler, 1u, cs},
        {7u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {8u, vk::DescriptorType::eStorageImage, 1u, cs},
        {9u, vk::DescriptorType::eStorageImage, 1u, cs},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, cs},
    }};
    spatial_set0_dsl_ = Check<"create ReSTIR DI spatial DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(spat_b.size()),
            .pBindings = spat_b.data(),
        }));

    // Pass 3: Post-Shading RGBA16F Temporal Accumulation (11 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 11> tmp_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eSampledImage, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampledImage, 1u, cs},
        {6u, vk::DescriptorType::eSampledImage, 1u, cs},
        {7u, vk::DescriptorType::eSampler, 1u, cs},
        {8u, vk::DescriptorType::eStorageImage, 1u, cs},
        {9u, vk::DescriptorType::eStorageImage, 1u, cs},
        {10u, vk::DescriptorType::eSampledImage, 1u, cs},
    }};
    temporal_set0_dsl_ = Check<"create ReSTIR DI temporal DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(tmp_b.size()),
            .pBindings = tmp_b.data(),
        }));

    // Pass 4: Joint-Bilateral A-Trous (7 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 7> at_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eSampledImage, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampler, 1u, cs},
        {5u, vk::DescriptorType::eStorageImage, 1u, cs},
        {6u, vk::DescriptorType::eStorageImage, 1u, cs},
    }};
    atrous_set0_dsl_ = Check<"create ReSTIR DI atrous DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(at_b.size()),
            .pBindings = at_b.data(),
        }));

    // Pass 4: Full-Res Composite & Debug Blit (9 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 9> cmp_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, fs},
        {1u, vk::DescriptorType::eSampledImage, 1u, fs},
        {2u, vk::DescriptorType::eSampledImage, 1u, fs},
        {3u, vk::DescriptorType::eSampledImage, 1u, fs},
        {4u, vk::DescriptorType::eSampledImage, 1u, fs},
        {5u, vk::DescriptorType::eSampledImage, 1u, fs},
        {6u, vk::DescriptorType::eSampledImage, 1u, fs},
        {7u, vk::DescriptorType::eSampler, 1u, fs},
        {8u, vk::DescriptorType::eSampler, 1u, fs},
    }};
    comp_set0_dsl_ = Check<"create ReSTIR DI comp DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(cmp_b.size()),
            .pBindings = cmp_b.data(),
        }));

    empty_set1_dsl_ = Check<"create ReSTIR DI empty set1 DSL">(
        dev.createDescriptorSetLayoutUnique({}));

    const std::array<vk::DescriptorPoolSize, 6> psizes{{
        {vk::DescriptorType::eAccelerationStructureKHR, kFramesInFlight * 2u},
        {vk::DescriptorType::eStorageBuffer, kFramesInFlight * 16u},
        {vk::DescriptorType::eUniformBuffer, kFramesInFlight * 8u},
        {vk::DescriptorType::eSampledImage, kFramesInFlight * 48u},
        {vk::DescriptorType::eSampler, kFramesInFlight * 16u},
        {vk::DescriptorType::eStorageImage, kFramesInFlight * 16u},
    }};
    desc_pool_ = Check<"create ReSTIR DI desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kFramesInFlight * 8u + 1u,
        .poolSizeCount = u32(psizes.size()),
        .pPoolSizes = psizes.data(),
    }));

    auto alloc_set = [&](vk::DescriptorSetLayout dsl) -> vk::DescriptorSet {
        return Check<"alloc ReSTIR DI DS">(dev.allocateDescriptorSets({
            .descriptorPool = *desc_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &dsl,
        }))[0];
    };
    empty_set1_ = alloc_set(*empty_set1_dsl_);
    for (auto& s : ring_) {
        s.initial_set0 = alloc_set(*initial_set0_dsl_);
        s.spatial_set0 = alloc_set(*spatial_set0_dsl_);
        s.temporal_set0 = alloc_set(*temporal_set0_dsl_);
        s.atrous_set0[0] = alloc_set(*atrous_set0_dsl_);
        s.atrous_set0[1] = alloc_set(*atrous_set0_dsl_);
        s.atrous_set0[2] = alloc_set(*atrous_set0_dsl_);
        s.comp_set0 = alloc_set(*comp_set0_dsl_);
        s.debug_set0 = alloc_set(*comp_set0_dsl_);
    }

    const vk::DescriptorSetLayout set2_dsl =
        (bindless_ && bindless_->IsAvailable()) ? bindless_->SetLayout()
                                                : *fallback_set2_dsl_;

    const std::array<vk::DescriptorSetLayout, 3> init_dsls{
        *initial_set0_dsl_, *empty_set1_dsl_, set2_dsl};
    initial_pipe_layout_ = Check<"create ReSTIR DI initial PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(init_dsls.size()),
        .pSetLayouts = init_dsls.data(),
    }));

    const vk::DescriptorSetLayout spat_dsl = *spatial_set0_dsl_;
    spatial_pipe_layout_ = Check<"create ReSTIR DI spatial PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &spat_dsl,
    }));

    const vk::DescriptorSetLayout tmp_dsl = *temporal_set0_dsl_;
    temporal_pipe_layout_ = Check<"create ReSTIR DI temporal PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &tmp_dsl,
    }));

    const vk::PushConstantRange at_pcr{cs, 0u, sizeof(RtRestirDiAtrousPush)};
    const vk::DescriptorSetLayout at_dsl = *atrous_set0_dsl_;
    atrous_pipe_layout_ = Check<"create ReSTIR DI atrous PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &at_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &at_pcr,
    }));

    const vk::PushConstantRange cmp_pcr{fs, 0u, sizeof(RtRestirDiCompPush)};
    const vk::DescriptorSetLayout cmp_dsl = *comp_set0_dsl_;
    comp_pipe_layout_ = Check<"create ReSTIR DI comp PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &cmp_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &cmp_pcr,
    }));

    const vk::PipelineCache vk_pc =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : VK_NULL_HANDLE;
    const u32 omm_spec_val = instance_.IsOpacityMicromapSupported() ? 1u : 0u;
    const vk::SpecializationMapEntry omm_entry{
        .constantID = 7u, .offset = 0u, .size = sizeof(u32)};
    const vk::SpecializationInfo omm_spec{
        .mapEntryCount = 1u,
        .pMapEntries = &omm_entry,
        .dataSize = sizeof(u32),
        .pData = &omm_spec_val,
    };

    auto make_cs = [&](const u32* words, size_t bytes, vk::PipelineLayout pl, const char* name,
                       const vk::SpecializationInfo* spec) -> vk::UniquePipeline {
        auto mod = CreateShaderMod(dev, words, bytes);
        auto res = dev.createComputePipelineUnique(
            vk_pc, {
                       .stage =
                           {
                               .stage = cs,
                               .module = *mod,
                               .pName = "main",
                               .pSpecializationInfo = spec,
                           },
                       .layout = pl,
                   });
        if (res.result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "[RtRestirDi] Failed to create compute pipeline {}", name);
            return {};
        }
        SetObjectName(dev, *res.value, name);
        return std::move(res.value);
    };

    const bool use_omm2 = instance_.IsOpacityMicromapSupported();
    initial_pipe_ = make_cs(
        use_omm2 ? RT_RESTIR_DI_INITIAL_OMM2_COMP : RT_RESTIR_DI_INITIAL_COMP,
        use_omm2 ? sizeof(RT_RESTIR_DI_INITIAL_OMM2_COMP) : sizeof(RT_RESTIR_DI_INITIAL_COMP),
        *initial_pipe_layout_, "RtRestirDi:Initial", &omm_spec);
    spatial_pipe_ = make_cs(RT_RESTIR_DI_SPATIAL_COMP, sizeof(RT_RESTIR_DI_SPATIAL_COMP),
                            *spatial_pipe_layout_, "RtRestirDi:Spatial", &omm_spec);
    temporal_pipe_ = make_cs(RT_RESTIR_DI_TEMPORAL_COMP, sizeof(RT_RESTIR_DI_TEMPORAL_COMP),
                             *temporal_pipe_layout_, "RtRestirDi:Temporal", nullptr);
    atrous_pipe_ = make_cs(RT_RESTIR_DI_ATROUS_COMP, sizeof(RT_RESTIR_DI_ATROUS_COMP),
                           *atrous_pipe_layout_, "RtRestirDi:ATrous", nullptr);
    if (!initial_pipe_ || !spatial_pipe_ || !temporal_pipe_ || !atrous_pipe_) {
        init_failed_ = true;
        return false;
    }

    comp_vs_ = CreateShaderMod(dev, FULLSCREEN_VERT, sizeof(FULLSCREEN_VERT));
    comp_fs_ = CreateShaderMod(dev, RT_RESTIR_DI_COMPOSITE_FRAG, sizeof(RT_RESTIR_DI_COMPOSITE_FRAG));
    pipes_ready_ = true;
    return true;
}

bool VkRtRestirDiPass::EnsureInitialized() {
    if (!EnsurePipelines()) {
        return false;
    }
    if (initialized_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        auto& s = ring_[i];
        if (!s.ubo.handle) {
            s.ubo = CreateOwnedBuffer(sizeof(RtRestirDiUbo),
                                      vk::BufferUsageFlagBits::eUniformBuffer, "RT:RestirDiUbo",
                                      /*host_visible=*/true);
        }
        if (!s.stats_buf.handle) {
            s.stats_buf = CreateOwnedBuffer(
                sizeof(RtRestirDiGpuCounters),
                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
                "RT:RestirDiStats", /*host_visible=*/true);
        }
        if (!s.timing_pool) {
            s.timing_pool = Check<"create ReSTIR DI query pool">(dev.createQueryPoolUnique({
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = kQueriesPerFrame,
            }));
        }
        if (!s.ubo.handle || !s.stats_buf.handle) {
            init_failed_ = true;
            return false;
        }
    }
    initialized_ = true;
    return true;
}

bool VkRtRestirDiPass::EnsureTargets(u32 full_w, u32 full_h) {
    const u32 hw = std::max((full_w + 1u) / 2u, 1u);
    const u32 hh = std::max((full_h + 1u) / 2u, 1u);
    if (full_w_ == full_w && full_h_ == full_h && half_w_ == hw && half_h_ == hh &&
        reservoir_buf_[0].handle && gbuf_hist_[0].img.image && diff_hist_[0].img.image &&
        diff_raw_.img.image) {
        return true;
    }
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    for (auto& rb : reservoir_buf_) {
        RetireBufferDeferred(retire_tick, rb);
    }
    for (auto& gb : gbuf_hist_) {
        RetireImageDeferred(retire_tick, gb);
    }
    for (auto& dh : diff_hist_) {
        RetireImageDeferred(retire_tick, dh);
    }
    for (auto& sh : spec_hist_) {
        RetireImageDeferred(retire_tick, sh);
    }
    for (OwnedImage* im : {&diff_raw_, &spec_raw_, &diff_ping_, &spec_ping_}) {
        RetireImageDeferred(retire_tick, *im);
    }

    const u64 res_bytes = static_cast<u64>(hw) * static_cast<u64>(hh) * sizeof(GpuRestirDiReservoir);
    reservoir_buf_[0] = CreateOwnedBuffer(
        res_bytes, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
        "RT:RestirDiRes0", /*host_visible=*/false);
    reservoir_buf_[1] = CreateOwnedBuffer(
        res_bytes, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
        "RT:RestirDiRes1", /*host_visible=*/false);
    gbuf_hist_[0] = CreateOwnedImage(hw, hh, vk::Format::eR32Uint, "RT:RestirDiGbuf0");
    gbuf_hist_[1] = CreateOwnedImage(hw, hh, vk::Format::eR32Uint, "RT:RestirDiGbuf1");
    diff_hist_[0] = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RT:RestirDiDiffH0");
    diff_hist_[1] = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RT:RestirDiDiffH1");
    spec_hist_[0] = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RT:RestirDiSpecH0");
    spec_hist_[1] = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RT:RestirDiSpecH1");
    diff_raw_ = CreateOwnedImage(hw, hh, vk::Format::eB10G11R11UfloatPack32, "RT:RestirDiDiffRaw");
    spec_raw_ = CreateOwnedImage(hw, hh, vk::Format::eB10G11R11UfloatPack32, "RT:RestirDiSpecRaw");
    diff_ping_ = CreateOwnedImage(hw, hh, vk::Format::eB10G11R11UfloatPack32, "RT:RestirDiDiffPing");
    spec_ping_ = CreateOwnedImage(hw, hh, vk::Format::eB10G11R11UfloatPack32, "RT:RestirDiSpecPing");

    if (!reservoir_buf_[0].handle || !reservoir_buf_[1].handle || !gbuf_hist_[0].img.image ||
        !gbuf_hist_[1].img.image || !diff_hist_[0].img.image || !diff_hist_[1].img.image ||
        !spec_hist_[0].img.image || !spec_hist_[1].img.image || !diff_raw_.img.image ||
        !spec_raw_.img.image || !diff_ping_.img.image || !spec_ping_.img.image) {
        init_failed_ = true;
        return false;
    }

    full_w_ = full_w;
    full_h_ = full_h;
    half_w_ = hw;
    half_h_ = hh;
    targets_primed_ = false;
    has_prev_cam_ = false;

    total_vram_bytes_ = reservoir_buf_[0].size_bytes + reservoir_buf_[1].size_bytes +
                        gbuf_hist_[0].size_bytes + gbuf_hist_[1].size_bytes +
                        diff_hist_[0].size_bytes + diff_hist_[1].size_bytes +
                        spec_hist_[0].size_bytes + spec_hist_[1].size_bytes +
                        diff_raw_.size_bytes + spec_raw_.size_bytes +
                        diff_ping_.size_bytes + spec_ping_.size_bytes;
    stats_.vram_bytes = total_vram_bytes_;
    stats_.half_w = hw;
    stats_.half_h = hh;
    return true;
}

vk::Pipeline VkRtRestirDiPass::GetOrCreateCompositePipeline(vk::Format color_format,
                                                            bool opaque_debug) {
    const CompPipeKey key{color_format, opaque_debug};
    if (const auto it = comp_pipes_.find(key); it != comp_pipes_.end()) {
        return *it->second;
    }
    const vk::Device dev = instance_.GetDevice();
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex, .module = *comp_vs_, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment, .module = *comp_fs_, .pName = "main"},
    }};
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1u, .scissorCount = 1u};
    const vk::PipelineRasterizationStateCreateInfo rs{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState cb_att =
        opaque_debug
            ? vk::PipelineColorBlendAttachmentState{
                  .blendEnable = VK_FALSE,
                  .colorWriteMask = vk::ColorComponentFlagBits::eR |
                                    vk::ColorComponentFlagBits::eG |
                                    vk::ColorComponentFlagBits::eB |
                                    vk::ColorComponentFlagBits::eA,
              }
            : vk::PipelineColorBlendAttachmentState{
                  .blendEnable = VK_TRUE,
                  .srcColorBlendFactor = vk::BlendFactor::eOne,
                  .dstColorBlendFactor = vk::BlendFactor::eOne,
                  .colorBlendOp = vk::BlendOp::eAdd,
                  .srcAlphaBlendFactor = vk::BlendFactor::eZero,
                  .dstAlphaBlendFactor = vk::BlendFactor::eOne,
                  .alphaBlendOp = vk::BlendOp::eAdd,
                  .colorWriteMask = vk::ColorComponentFlagBits::eR |
                                    vk::ColorComponentFlagBits::eG |
                                    vk::ColorComponentFlagBits::eB,
              };
    const vk::PipelineColorBlendStateCreateInfo cb{.attachmentCount = 1u, .pAttachments = &cb_att};
    const std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = u32(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rend_info{
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_format,
    };
    auto pipe = Check<"create ReSTIR DI comp pipeline">(dev.createGraphicsPipelineUnique(
        {},
        {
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
            .layout = *comp_pipe_layout_,
        }));
    const vk::Pipeline handle = *pipe;
    SetObjectName(dev, handle, opaque_debug ? "RtRestirDi:DebugBlit" : "RtRestirDi:Composite");
    comp_pipes_.emplace(key, std::move(pipe));
    return handle;
}

void VkRtRestirDiPass::PollCompletedTimings() {
    const vk::Device dev = instance_.GetDevice();
    for (auto& s : ring_) {
        if (!s.timing_pending || s.last_used_tick == 0u || !scheduler_.IsFree(s.last_used_tick)) {
            continue;
        }
        s.timing_pending = false;
        if (s.timing_pool) {
            std::array<u64, kQueriesPerFrame> ts{};
            const auto res = dev.getQueryPoolResults(
                *s.timing_pool, 0u, kQueriesPerFrame, sizeof(ts), ts.data(), sizeof(u64),
                vk::QueryResultFlagBits::e64);
            if (res == vk::Result::eSuccess) {
                auto dt_ms = [&](u32 a, u32 b) -> float {
                    return (ts[b] > ts[a])
                               ? static_cast<float>(double(ts[b] - ts[a]) * timestamp_period_ns_ *
                                                    1e-6)
                               : 0.0f;
                };
                const float alpha = 0.25f;
                auto ema = [alpha](float& dst, float v) {
                    dst = (dst <= 0.0001f) ? v : (dst * (1.0f - alpha) + v * alpha);
                };
                ema(stats_.ms_initial, dt_ms(0u, 1u));
                ema(stats_.ms_spatial, dt_ms(2u, 3u));
                ema(stats_.ms_temporal, dt_ms(4u, 5u));
                ema(stats_.ms_atrous, dt_ms(6u, 7u));
                ema(stats_.ms_composite, dt_ms(8u, 9u));
            }
        }
        if (s.stats_buf.mapped) {
            if (!s.stats_buf.is_coherent) {
                vmaInvalidateAllocation(instance_.GetAllocator(), s.stats_buf.alloc, 0u,
                                        sizeof(RtRestirDiGpuCounters));
            }
            RtRestirDiGpuCounters cnt{};
            std::memcpy(&cnt, s.stats_buf.mapped, sizeof(cnt));
            stats_.traced_rays = cnt.traced_rays;
            stats_.visible_rays = cnt.visible_rays;
            stats_.spatial_confirm_rays = cnt.confirm_rays;
            stats_.emissive_wins = cnt.emissive_wins;
            stats_.btl_wins = cnt.btl_wins;
        }
    }
}

bool VkRtRestirDiPass::Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtRestirDiFrameInputs& in, int mode, vk::Image proxy_img,
                               u32 proxy_w, u32 proxy_h) {
    if (!hw_supported_ || mode <= 0 || !in.cam.valid || !hdr_view || !in.depth_view ||
        !in.normal_view || !in.mat_view || !in.g0_view || !in.g2_view) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    if (!tlas || !meta_buf) {
        return false;
    }
    if (!EnsureInitialized()) {
        return false;
    }

    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 32u && proxy_h >= 32u);
    const u32 w = use_proxy ? proxy_w : hdr_image.info.size.width;
    const u32 h = use_proxy ? proxy_h : hdr_image.info.size.height;
    if (w < 32u || h < 32u) {
        return false;
    }
    if (!EnsureTargets(w, h)) {
        return false;
    }

    PollCompletedTimings();
    DrainDeferredDeletions(/*force_all=*/false);

    // Select a free ring slot (never overwrite a slot still in flight).
    u32 slot_idx = ring_cursor_;
    bool found_free = false;
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        const u32 cand = (ring_cursor_ + i) % kFramesInFlight;
        if (ring_[cand].last_used_tick == 0u || scheduler_.IsFree(ring_[cand].last_used_tick)) {
            slot_idx = cand;
            found_free = true;
            break;
        }
    }
    if (!found_free) {
        scheduler_.Wait(ring_[slot_idx].last_used_tick);
        PollCompletedTimings();
    }
    ring_cursor_ = (slot_idx + 1u) % kFramesInFlight;
    active_ring_slot_ = slot_idx;
    auto& slot = ring_[slot_idx];
    if (!slot.ubo.mapped || !slot.stats_buf.mapped) {
        return false;
    }

    const bool has_em = rt_emissive_pool_.BuiltThisFrame() &&
                        rt_emissive_pool_.ActiveHeaderBuffer() &&
                        rt_emissive_pool_.ActiveLightsBuffer() &&
                        rt_emissive_pool_.ActiveCdfBuffer();
    const bool full_mode = (mode >= static_cast<int>(RtRestirDiMode::FullDirectEmissive));
    const bool has_btl = full_mode && in.clustered_lights != nullptr &&
                         in.clustered_lights->DispatchedThisFrame() &&
                         in.clustered_lights->ActiveLightCount() > 0u &&
                         in.clustered_lights->ActiveLightsBuffer() &&
                         in.clustered_lights->ActiveGridBuffer() &&
                         in.clustered_lights->ActiveIndicesBuffer();
    if (!has_em && !has_btl) {
        return false;
    }

    const bool has_spot_projs =
        has_btl && in.clustered_lights->ActiveSpotProjCount() > 0u &&
        bool(in.clustered_lights->ActiveSpotProjBuffer());
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());

    // Advance ping-pong indices.
    const u32 prev_h = hist_idx_;
    const u32 cur_h = hist_idx_ ^ 1u;
    hist_idx_ = cur_h;
    const u32 cur_frame = ++frame_idx_;

    // Compute camera discontinuity & temporal validity.
    bool hist_valid = false;
    if (targets_primed_ && has_prev_cam_ && prev_cam_.valid && prev_mode_ == mode) {
        const float dx = in.cam.inv_view[3] - prev_cam_.inv_view[3];
        const float dy = in.cam.inv_view[7] - prev_cam_.inv_view[7];
        const float dz = in.cam.inv_view[11] - prev_cam_.inv_view[11];
        const float dist2 = dx * dx + dy * dy + dz * dz;
        hist_valid = (dist2 < 64.0f);
    }

    RtRestirDiUbo ubo{};
    std::memcpy(ubo.cur_inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(ubo.cur_inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(ubo.cur_inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(ubo.cur_view_row0, &in.cam.view[0], 16u);
    std::memcpy(ubo.cur_view_row1, &in.cam.view[4], 16u);
    std::memcpy(ubo.cur_view_row2, &in.cam.view[8], 16u);
    if (hist_valid) {
        MulRowMajor3x4(prev_cam_.view, in.cam.inv_view, ubo.reproject_row0, ubo.reproject_row1,
                       ubo.reproject_row2);
        std::memcpy(ubo.prev_proj, prev_cam_.proj.data(), 16u);
        ubo.jitter_params[2] = prev_cam_.jitter[0] / float(w);
        ubo.jitter_params[3] = prev_cam_.jitter[1] / float(h);
    } else {
        ubo.reproject_row0[0] = 1.0f;
        ubo.reproject_row1[1] = 1.0f;
        ubo.reproject_row2[2] = 1.0f;
        std::memcpy(ubo.prev_proj, in.cam.proj.data(), 16u);
        ubo.jitter_params[2] = in.cam.jitter[0] / float(w);
        ubo.jitter_params[3] = in.cam.jitter[1] / float(h);
    }
    std::memcpy(ubo.cur_proj, in.cam.proj.data(), 16u);
    ubo.jitter_params[0] = in.cam.jitter[0] / float(w);
    ubo.jitter_params[1] = in.cam.jitter[1] / float(h);
    ubo.inv_dims[0] = 1.0f / float(half_w_);
    ubo.inv_dims[1] = 1.0f / float(half_h_);
    ubo.inv_dims[2] = 1.0f / float(w);
    ubo.inv_dims[3] = 1.0f / float(h);
    ubo.dims[0] = half_w_;
    ubo.dims[1] = half_h_;
    ubo.dims[2] = w;
    ubo.dims[3] = h;

    u32 uflags = 0u;
    if (has_bindless) uflags |= kRestirDiUboFlagHasBindless;
    if (has_em) uflags |= kRestirDiUboFlagHasEmissive;
    if (has_btl) uflags |= kRestirDiUboFlagHasBtlClustered;
    if (full_mode) uflags |= kRestirDiUboFlagFullDirectMode;
    if (hist_valid) uflags |= kRestirDiUboFlagHistValid;
    if (has_btl && in.clustered_lights->ActiveZNegForward()) uflags |= kRestirDiUboFlagZNegForward;
    if (has_spot_projs) uflags |= kRestirDiUboFlagHasSpotProjs;
    if (EnvBoolFalse("BB_RT_RESTIR_DI_TRACE")) uflags |= kRestirDiUboFlagSkipRayQuery;
    if (EnvBoolFalse("BB_RT_RESTIR_DI_TEMPORAL")) uflags |= kRestirDiUboFlagSkipTemporal;
    if (EnvBoolFalse("BB_RT_RESTIR_DI_SPATIAL")) uflags |= kRestirDiUboFlagSkipSpatial;
    if (EnvBoolFalse("BB_RT_RESTIR_DI_ATROUS")) uflags |= kRestirDiUboFlagSkipAtrous;
    const bool has_obj_mv = bool(in.obj_motion_view);
    if (has_obj_mv) uflags |= kRestirDiUboFlagHasObjMotion;

    ubo.ctrl0[0] = uflags;
    ubo.ctrl0[1] = cur_frame;
    ubo.ctrl0[2] = 12u; // Exact exhaustive LDS RIS over local candles/BTL + 6-tap mesh CDF
    ubo.ctrl0[3] = 10u; // Stable temporal reservoir M cap (anchored stationary candles -> 0 shimmer)

    ubo.cluster_params[0] = kClusterTilesX;
    ubo.cluster_params[1] = kClusterTilesY;
    ubo.cluster_params[2] = kClusterSlicesZ;
    ubo.cluster_params[3] = has_btl ? in.clustered_lights->ActiveLightCount() : 0u;
    if (has_btl) {
        const auto dp = in.clustered_lights->ActiveDepthParams();
        ubo.cluster_depth[0] = dp.z_near;
        ubo.cluster_depth[1] =
            (dp.log_far_over_near > 1e-6f) ? (1.0f / dp.log_far_over_near) : 0.0f;
        ubo.cluster_depth[2] = static_cast<float>(in.clustered_lights->ActiveSpotProjCount());
    } else {
        ubo.cluster_depth[0] = 0.1f;
        ubo.cluster_depth[1] = 0.1f;
        ubo.cluster_depth[2] = 0.0f;
    }
    ubo.cluster_depth[3] = 4.5f; // Tight Pairwise-MIS spatial radius in half-res px (~9 full-res px)

    ubo.tunings[0] = 1.0f;  // Emissive gain (modulated further in composite via intensity)
    ubo.tunings[1] = 1.0f;  // BTL gain
    ubo.tunings[2] = 96.0f; // Max reach in meters
    ubo.tunings[3] = 14.0f; // Raw irradiance firefly clamp
    {
        float lp[3]{0.0f, 0.0f, 0.0f};
        const bool has_lp = BbGuestHooks::GetRtPlayerHandLanternPos(lp);
        ubo.player_lantern_pos[0] = lp[0];
        ubo.player_lantern_pos[1] = lp[1];
        ubo.player_lantern_pos[2] = lp[2];
        ubo.player_lantern_pos[3] = has_lp ? 1.0f : 0.0f;
    }

    std::memcpy(slot.ubo.mapped, &ubo, sizeof(ubo));
    if (!slot.ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.ubo.alloc, 0u, sizeof(ubo));
    }

    // Bind descriptors for all 4 passes.
    const vk::Device dev = instance_.GetDevice();
    const vk::Buffer dummy_b{dummy_ssbo_.handle};

    const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo ubo_bi{vk::Buffer{slot.ubo.handle}, 0u, sizeof(ubo)};
    const vk::DescriptorBufferInfo em_hdr_bi{
        has_em ? rt_emissive_pool_.ActiveHeaderBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo em_lights_bi{
        has_em ? rt_emissive_pool_.ActiveLightsBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo em_cdf_bi{
        has_em ? rt_emissive_pool_.ActiveCdfBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo btl_lights_bi{
        has_btl ? in.clustered_lights->ActiveLightsBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo btl_grid_bi{
        has_btl ? in.clustered_lights->ActiveGridBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo btl_idx_bi{
        has_btl ? in.clustered_lights->ActiveIndicesBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo btl_spot_bi{
        has_spot_projs ? in.clustered_lights->ActiveSpotProjBuffer() : dummy_b, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo prev_res_bi{vk::Buffer{reservoir_buf_[prev_h].handle}, 0u,
                                               VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo curr_res_bi{vk::Buffer{reservoir_buf_[cur_h].handle}, 0u,
                                               VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo stats_bi{vk::Buffer{slot.stats_buf.handle}, 0u,
                                            sizeof(RtRestirDiGpuCounters)};

    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo mat_ii{VK_NULL_HANDLE, in.mat_view, in.mat_layout};
    const vk::DescriptorImageInfo g0_ii{VK_NULL_HANDLE, in.g0_view, in.g0_layout};
    const vk::DescriptorImageInfo g2_ii{VK_NULL_HANDLE, in.g2_view, in.g2_layout};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const vk::DescriptorImageInfo gb_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dh_pr{VK_NULL_HANDLE, *diff_hist_[prev_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sh_pr{VK_NULL_HANDLE, *spec_hist_[prev_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dh_cg{VK_NULL_HANDLE, *diff_hist_[cur_h].view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sh_cg{VK_NULL_HANDLE, *spec_hist_[cur_h].view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dh_cr{VK_NULL_HANDLE, *diff_hist_[cur_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sh_cr{VK_NULL_HANDLE, *spec_hist_[cur_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dr_g{VK_NULL_HANDLE, *diff_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dr_r{VK_NULL_HANDLE, *diff_raw_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sr_g{VK_NULL_HANDLE, *spec_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sr_r{VK_NULL_HANDLE, *spec_raw_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dp_g{VK_NULL_HANDLE, *diff_ping_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dp_r{VK_NULL_HANDLE, *diff_ping_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sp_g{VK_NULL_HANDLE, *spec_ping_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sp_r{VK_NULL_HANDLE, *spec_ping_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo obj_mv_ii{
        VK_NULL_HANDLE, has_obj_mv ? in.obj_motion_view : *gbuf_hist_[prev_h].view,
        has_obj_mv ? in.obj_motion_layout : vk::ImageLayout::eShaderReadOnlyOptimal};

    std::array<vk::WriteDescriptorSet, 80> writes{};
    u32 wn = 0u;
    auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                  const vk::DescriptorImageInfo* ii) {
        writes[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
    };
    auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                  const vk::DescriptorBufferInfo* bi) {
        writes[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
    };

    // Pass 1: Initial + Temporal (19 bindings)
    writes[wn++] = {
        .pNext = &as_w,
        .dstSet = slot.initial_set0,
        .dstBinding = 0u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
    };
    pb(slot.initial_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    pb(slot.initial_set0, 2u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    pi(slot.initial_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.initial_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.initial_set0, 5u, vk::DescriptorType::eSampledImage, &mat_ii);
    pi(slot.initial_set0, 6u, vk::DescriptorType::eSampledImage, &gb_pr);
    pi(slot.initial_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
    pb(slot.initial_set0, 8u, vk::DescriptorType::eStorageBuffer, &em_hdr_bi);
    pb(slot.initial_set0, 9u, vk::DescriptorType::eStorageBuffer, &em_lights_bi);
    pb(slot.initial_set0, 10u, vk::DescriptorType::eStorageBuffer, &em_cdf_bi);
    pb(slot.initial_set0, 11u, vk::DescriptorType::eStorageBuffer, &btl_lights_bi);
    pb(slot.initial_set0, 12u, vk::DescriptorType::eStorageBuffer, &btl_grid_bi);
    pb(slot.initial_set0, 13u, vk::DescriptorType::eStorageBuffer, &btl_idx_bi);
    pb(slot.initial_set0, 14u, vk::DescriptorType::eStorageBuffer, &btl_spot_bi);
    pb(slot.initial_set0, 15u, vk::DescriptorType::eStorageBuffer, &prev_res_bi);
    pb(slot.initial_set0, 16u, vk::DescriptorType::eStorageBuffer, &curr_res_bi);
    pi(slot.initial_set0, 17u, vk::DescriptorType::eStorageImage, &gb_cg);
    pb(slot.initial_set0, 18u, vk::DescriptorType::eStorageBuffer, &stats_bi);
    pi(slot.initial_set0, 19u, vk::DescriptorType::eSampledImage, &obj_mv_ii);

    // Pass 2: Spatial + Opaque Confirm + PBR (11 bindings, set 0 only)
    writes[wn++] = {
        .pNext = &as_w,
        .dstSet = slot.spatial_set0,
        .dstBinding = 0u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
    };
    pb(slot.spatial_set0, 1u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    pi(slot.spatial_set0, 2u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.spatial_set0, 3u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.spatial_set0, 4u, vk::DescriptorType::eSampledImage, &mat_ii);
    pi(slot.spatial_set0, 5u, vk::DescriptorType::eSampledImage, &gb_cr);
    pi(slot.spatial_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
    pb(slot.spatial_set0, 7u, vk::DescriptorType::eStorageBuffer, &curr_res_bi);
    pi(slot.spatial_set0, 8u, vk::DescriptorType::eStorageImage, &dr_g);
    pi(slot.spatial_set0, 9u, vk::DescriptorType::eStorageImage, &sr_g);
    pb(slot.spatial_set0, 10u, vk::DescriptorType::eStorageBuffer, &stats_bi);

    // Pass 3: Post-Shading RGBA16F Temporal Accumulation (10 bindings)
    pb(slot.temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    pi(slot.temporal_set0, 1u, vk::DescriptorType::eSampledImage, &dr_r);
    pi(slot.temporal_set0, 2u, vk::DescriptorType::eSampledImage, &sr_r);
    pi(slot.temporal_set0, 3u, vk::DescriptorType::eSampledImage, &dh_pr);
    pi(slot.temporal_set0, 4u, vk::DescriptorType::eSampledImage, &sh_pr);
    pi(slot.temporal_set0, 5u, vk::DescriptorType::eSampledImage, &gb_cr);
    pi(slot.temporal_set0, 6u, vk::DescriptorType::eSampledImage, &gb_pr);
    pi(slot.temporal_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.temporal_set0, 8u, vk::DescriptorType::eStorageImage, &dh_cg);
    pi(slot.temporal_set0, 9u, vk::DescriptorType::eStorageImage, &sh_cg);
    pi(slot.temporal_set0, 10u, vk::DescriptorType::eSampledImage, &obj_mv_ii);

    // Pass 4: 3-Pass Joint-Bilateral A-Trous:
    //   Pass 0 (step=1): hist[cur] -> ping
    //   Pass 1 (step=2): ping -> raw
    //   Pass 2 (step=4): raw -> ping (final denoised output!)
    pb(slot.atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    pi(slot.atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &dh_cr);
    pi(slot.atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &sh_cr);
    pi(slot.atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
    pi(slot.atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &dp_g);
    pi(slot.atrous_set0[0], 6u, vk::DescriptorType::eStorageImage, &sp_g);

    pb(slot.atrous_set0[1], 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    pi(slot.atrous_set0[1], 1u, vk::DescriptorType::eSampledImage, &dp_r);
    pi(slot.atrous_set0[1], 2u, vk::DescriptorType::eSampledImage, &sp_r);
    pi(slot.atrous_set0[1], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
    pi(slot.atrous_set0[1], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.atrous_set0[1], 5u, vk::DescriptorType::eStorageImage, &dr_g);
    pi(slot.atrous_set0[1], 6u, vk::DescriptorType::eStorageImage, &sr_g);

    pb(slot.atrous_set0[2], 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    pi(slot.atrous_set0[2], 1u, vk::DescriptorType::eSampledImage, &dr_r);
    pi(slot.atrous_set0[2], 2u, vk::DescriptorType::eSampledImage, &sr_r);
    pi(slot.atrous_set0[2], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
    pi(slot.atrous_set0[2], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.atrous_set0[2], 5u, vk::DescriptorType::eStorageImage, &dp_g);
    pi(slot.atrous_set0[2], 6u, vk::DescriptorType::eStorageImage, &sp_g);

    // Pass 5: Full-Res Additive Composite reads final A-Trous output (`diff_ping_`, `spec_ping_`)
    pi(slot.comp_set0, 0u, vk::DescriptorType::eSampledImage, &dp_r);
    pi(slot.comp_set0, 1u, vk::DescriptorType::eSampledImage, &sp_r);
    pi(slot.comp_set0, 2u, vk::DescriptorType::eSampledImage, &gb_cr);
    pi(slot.comp_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.comp_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.comp_set0, 5u, vk::DescriptorType::eSampledImage, &g0_ii);
    pi(slot.comp_set0, 6u, vk::DescriptorType::eSampledImage, &g2_ii);
    pi(slot.comp_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.comp_set0, 8u, vk::DescriptorType::eSampler, &sl_ii);

    dev.updateDescriptorSets(wn, writes.data(), 0u, nullptr);

    scheduler_.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_Ssgi);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x2C2C0001ULL, w, h, static_cast<u32>(mode)),
                   [w, h, full_mode] {
                       return fmt::format("RT:ReSTIR DI ({}) {}x{} [VK_KHR_ray_query]",
                                          full_mode ? "Full+Emissive" : "Emissive", w, h);
                   });
    }

    const vk::Pipeline comp_pipe =
        GetOrCreateCompositePipeline(hdr_image.info.pixel_format, /*opaque_debug=*/false);
    const vk::QueryPool qpool = slot.timing_pool ? *slot.timing_pool : VK_NULL_HANDLE;
    const bool need_prime = !targets_primed_;
    targets_primed_ = true;

    const u32 half_gx = (half_w_ + 7u) >> 3u;
    const u32 half_gy = (half_h_ + 7u) >> 3u;
    const vk::DescriptorSet set2_ds =
        has_bindless ? bindless_->DescriptorSet() : fallback_set2_;
    const std::array<vk::DescriptorSet, 3> init_sets{slot.initial_set0, empty_set1_, set2_ds};
    const vk::DescriptorSet spat_ds = slot.spatial_set0;

    const vk::Buffer stats_h{slot.stats_buf.handle};
    const vk::Buffer prev_res_h{reservoir_buf_[prev_h].handle};
    const u64 prev_res_sz = reservoir_buf_[prev_h].size_bytes;
    const vk::Image gb_cur_img = gbuf_hist_[cur_h].img.image;
    const vk::Image gb_prv_img = gbuf_hist_[prev_h].img.image;
    const vk::Image dh_cur_img = diff_hist_[cur_h].img.image;
    const vk::Image dh_prv_img = diff_hist_[prev_h].img.image;
    const vk::Image sh_cur_img = spec_hist_[cur_h].img.image;
    const vk::Image sh_prv_img = spec_hist_[prev_h].img.image;
    const vk::Image dr_img = diff_raw_.img.image;
    const vk::Image sr_img = spec_raw_.img.image;
    const vk::Image dp_img = diff_ping_.img.image;
    const vk::Image sp_img = spec_ping_.img.image;

    const vk::ImageLayout gb_cur_old = gbuf_hist_[cur_h].layout;
    const vk::ImageLayout dh_cur_old = diff_hist_[cur_h].layout;
    const vk::ImageLayout sh_cur_old = spec_hist_[cur_h].layout;
    const vk::ImageLayout dr_old = diff_raw_.layout;
    const vk::ImageLayout sr_old = spec_raw_.layout;
    const vk::ImageLayout dp_old = diff_ping_.layout;
    const vk::ImageLayout sp_old = spec_ping_.layout;

    gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    diff_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    spec_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (need_prime) {
        gbuf_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        diff_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        spec_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    diff_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    spec_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    diff_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    spec_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;

    const vk::Pipeline init_p = *initial_pipe_;
    const vk::PipelineLayout init_pl = *initial_pipe_layout_;
    const vk::Pipeline spat_p = *spatial_pipe_;
    const vk::PipelineLayout spat_pl = *spatial_pipe_layout_;
    const vk::Pipeline tmp_p = *temporal_pipe_;
    const vk::PipelineLayout tmp_pl = *temporal_pipe_layout_;
    const vk::DescriptorSet tmp_ds = slot.temporal_set0;
    const vk::Pipeline at_p = *atrous_pipe_;
    const vk::PipelineLayout at_pl = *atrous_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> at_ds = slot.atrous_set0;
    const vk::PipelineLayout comp_pl = *comp_pipe_layout_;
    const vk::DescriptorSet comp_ds = slot.comp_set0;

    RtRestirDiCompPush comp_pc{};
    comp_pc.inv_half_w = 1.0f / float(half_w_);
    comp_pc.inv_half_h = 1.0f / float(half_h_);
    comp_pc.proj_z = in.cam.proj[2];
    comp_pc.proj_w = in.cam.proj[3];
    comp_pc.intensity = ClampRtRestirDiIntensity(in.intensity);
    comp_pc.max_dist = 96.0f;
    comp_pc.flags =
        (in.debug_mode == static_cast<int>(RtRestirDiDebugMode::Split)) ? kRestirDiCompFlagSplitRight
                                                                        : 0u;
    comp_pc.hdr_knee = 2.8f;

    scheduler_.Record([qpool, stats_h, need_prime, prev_res_h, prev_res_sz, gb_cur_img, gb_prv_img,
                       dh_cur_img, dh_prv_img, sh_cur_img, sh_prv_img, dr_img, sr_img, dp_img,
                       sp_img, gb_cur_old, dh_cur_old, sh_cur_old, dr_old, sr_old, dp_old, sp_old,
                       init_p, init_pl, init_sets, spat_p, spat_pl, spat_ds, tmp_p, tmp_pl,
                       tmp_ds, at_p, at_pl, at_ds, half_gx, half_gy](vk::CommandBuffer cmd) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto fs_st = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto cs_wr = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
        const auto ssbo_rw = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite;

        if (qpool) {
            cmd.resetQueryPool(qpool, 0u, kQueriesPerFrame);
        }
        cmd.fillBuffer(stats_h, 0u, sizeof(RtRestirDiGpuCounters), 0u);
        if (need_prime) {
            cmd.fillBuffer(prev_res_h, 0u, prev_res_sz, 0u);
        }

        std::array<vk::ImageMemoryBarrier2, 4> b0{};
        u32 n0 = 0u;
        b0[n0++] = MakeImgBarrier(gb_cur_img, gb_cur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        if (need_prime) {
            b0[n0++] = MakeImgBarrier(gb_prv_img, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            b0[n0++] = MakeImgBarrier(dh_prv_img, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            b0[n0++] = MakeImgBarrier(sh_prv_img, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
        }
        const vk::MemoryBarrier2 mb0{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = ssbo_rw | vk::AccessFlagBits2::eUniformRead |
                             vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb0,
            .imageMemoryBarrierCount = n0,
            .pImageMemoryBarriers = b0.data(),
        });

        // Pass 1: Initial RIS + Visibility + Temporal Reservoir Reuse
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 0u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, init_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, init_pl, 0u, u32(init_sets.size()),
                               init_sets.data(), 0u, nullptr);
        cmd.dispatch(half_gx, half_gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 1u);

        const std::array<vk::ImageMemoryBarrier2, 3> b1{{
            MakeImgBarrier(gb_cur_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
            MakeImgBarrier(dr_img, dr_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(sr_img, sr_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        const vk::MemoryBarrier2 mb1{
            .srcStageMask = cs_st,
            .srcAccessMask = cs_wr,
            .dstStageMask = cs_st,
            .dstAccessMask = ssbo_rw,
        };
        cmd.pipelineBarrier2({
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb1,
            .imageMemoryBarrierCount = u32(b1.size()),
            .pImageMemoryBarriers = b1.data(),
        });

        // Pass 2: Unbiased 3-Tap L1-Coherent Spatial Reuse + Deduped Opaque Confirm + Demodulated PBR
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 2u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, spat_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, spat_pl, 0u, 1u, &spat_ds, 0u,
                               nullptr);
        cmd.dispatch(half_gx, half_gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 3u);

        const std::array<vk::ImageMemoryBarrier2, 4> bt0{{
            MakeImgBarrier(dr_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(sr_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(dh_cur_img, dh_cur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(sh_cur_img, sh_cur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmd.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(bt0.size()),
            .pImageMemoryBarriers = bt0.data(),
        });

        // Pass 3: Post-Shading 16-bit FP16 Temporal Accumulation (eliminates multi-light switching sparkle)
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 4u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, tmp_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tmp_pl, 0u, 1u, &tmp_ds, 0u,
                               nullptr);
        cmd.dispatch(half_gx, half_gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 5u);

        const std::array<vk::ImageMemoryBarrier2, 4> b2{{
            MakeImgBarrier(dh_cur_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(sh_cur_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(dp_img, dp_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(sp_img, sp_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmd.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b2.size()),
            .pImageMemoryBarriers = b2.data(),
        });

        // Pass 4: 3-Pass Joint-Bilateral Edge-Stopping A-Trous (`step = 1, 2, 4`)
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 6u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);
        {
            const RtRestirDiAtrousPush p0{1, 0u, 1.55f, 48.0f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[0], 0u,
                                   nullptr);
            cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p0), &p0);
            cmd.dispatch(half_gx, half_gy, 1u);
        }
        const std::array<vk::ImageMemoryBarrier2, 4> b3{{
            MakeImgBarrier(dp_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(sp_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(dr_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(sr_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmd.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b3.size()),
            .pImageMemoryBarriers = b3.data(),
        });
        {
            const RtRestirDiAtrousPush p1{2, 1u, 1.25f, 48.0f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[1], 0u,
                                   nullptr);
            cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p1), &p1);
            cmd.dispatch(half_gx, half_gy, 1u);
        }
        const std::array<vk::ImageMemoryBarrier2, 4> b3b{{
            MakeImgBarrier(dr_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(sr_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(dp_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(sp_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmd.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b3b.size()),
            .pImageMemoryBarriers = b3b.data(),
        });
        {
            const RtRestirDiAtrousPush p2{4, 2u, 1.00f, 48.0f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[2], 0u,
                                   nullptr);
            cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p2), &p2);
            cmd.dispatch(half_gx, half_gy, 1u);
        }
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 7u);

        const std::array<vk::ImageMemoryBarrier2, 2> b4{{
            MakeImgBarrier(dp_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, fs_st, cs_rd),
            MakeImgBarrier(sp_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, fs_st, cs_rd),
        }};
        cmd.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b4.size()),
            .pImageMemoryBarriers = b4.data(),
        });
    });

    // Pass 5: Full-Res Pure Additive PBR Composite onto linear HDR (`cb0_img` or `proxy_img`).
    if (!use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                         vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime_.FlushBarriers();
    }

    scheduler_.Record([qpool, hdr_view, comp_pipe, comp_pl, comp_ds, comp_pc, w,
                       h](vk::CommandBuffer cmd) {
        if (qpool) cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, qpool, 8u);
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
        cmd.beginRendering(ri);
        cmd.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f});
        cmd.setScissor(0u, vk::Rect2D{{0, 0}, {w, h}});
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, comp_pipe);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, comp_pl, 0u, 1u, &comp_ds, 0u,
                               nullptr);
        cmd.pushConstants(comp_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(comp_pc),
                          &comp_pc);
        cmd.draw(3u, 1u, 0u, 0u);
        cmd.endRendering();
        if (qpool) cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eColorAttachmentOutput, qpool, 9u);
    });

    const u64 exec_tick = scheduler_.CurrentTick();
    slot.last_used_tick = exec_tick;
    slot.timing_pending = (qpool != VK_NULL_HANDLE);
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    rt_accel_.NoteConsumerSubmitTick(exec_tick);
    if (has_em) {
        rt_emissive_pool_.NoteConsumerSubmitTick(exec_tick);
    }

    prev_cam_ = in.cam;
    has_prev_cam_ = true;
    prev_mode_ = mode;
    was_active_ = true;
    ran_this_frame_ = true;

    stats_.active = true;
    stats_.mode = static_cast<u32>(mode);
    stats_.half_w = half_w_;
    stats_.half_h = half_h_;
    stats_.vram_bytes = total_vram_bytes_;
    PublishStats();
    return true;
}

bool VkRtRestirDiPass::ExecuteDebugBlit(float intensity, vk::Format hdr_format,
                                        vk::ImageView hdr_rt_view, vk::Image proxy_img,
                                        vk::ImageLayout proxy_restore_layout, u32 width,
                                        u32 height, vk::ImageView fallback_depth_view,
                                        vk::ImageLayout fallback_depth_layout) {
    if (!ran_this_frame_ || !hdr_rt_view || width < 4u || height < 4u || !diff_ping_.view ||
        !spec_ping_.view || !gbuf_hist_[hist_idx_].view || !dummy_rgba_img_.view) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();
    auto& slot = ring_[active_ring_slot_];
    const vk::Pipeline pipe = GetOrCreateCompositePipeline(hdr_format, /*opaque_debug=*/true);
    if (!pipe) {
        return false;
    }

    const bool has_depth = (fallback_depth_view != VK_NULL_HANDLE) && has_prev_cam_;
    const vk::DescriptorImageInfo dr_r{VK_NULL_HANDLE, *diff_ping_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sr_r{VK_NULL_HANDLE, *spec_ping_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_r{VK_NULL_HANDLE, *gbuf_hist_[hist_idx_].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dep_r{
        VK_NULL_HANDLE, has_depth ? fallback_depth_view : *dummy_rgba_img_.view,
        has_depth ? fallback_depth_layout : vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dm_r{VK_NULL_HANDLE, *dummy_rgba_img_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const std::array<vk::WriteDescriptorSet, 9> dw{{
        {.dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dr_r},
        {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &sr_r},
        {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gb_r},
        {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_r},
        {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dm_r},
        {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dm_r},
        {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dm_r},
        {.dstSet = slot.debug_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
    }};
    dev.updateDescriptorSets(dw, {});

    RtRestirDiCompPush pc{};
    pc.inv_half_w = 1.0f / float(std::max(half_w_, 1u));
    pc.inv_half_h = 1.0f / float(std::max(half_h_, 1u));
    pc.proj_z = has_depth ? prev_cam_.proj[2] : 0.0f;
    pc.proj_w = has_depth ? prev_cam_.proj[3] : 0.0f;
    pc.intensity = ClampRtRestirDiIntensity(intensity);
    pc.max_dist = 96.0f;
    pc.flags = kRestirDiCompFlagDebugOnly | (has_depth ? kRestirDiCompFlagDebugHasDepth : 0u);
    pc.hdr_knee = 2.8f;

    const vk::PipelineLayout pl = *comp_pipe_layout_;
    const vk::DescriptorSet ds = slot.debug_set0;
    scheduler_.EndRendering();
    scheduler_.Record([hdr_rt_view, proxy_img, proxy_restore_layout, pipe, pl, ds, pc, width,
                       height](vk::CommandBuffer cmd) {
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const auto to_att = MakeImgBarrier(
                proxy_img, proxy_restore_layout, vk::ImageLayout::eColorAttachmentOptimal,
                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                vk::AccessFlagBits2::eColorAttachmentWrite);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_att});
        }
        const vk::RenderingAttachmentInfo att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo ri{
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &att,
        };
        cmd.beginRendering(ri);
        cmd.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmd.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pl, 0u, 1u, &ds, 0u, nullptr);
        cmd.pushConstants(pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(pc), &pc);
        cmd.draw(3u, 1u, 0u, 0u);
        cmd.endRendering();
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const auto restore = MakeImgBarrier(
                proxy_img, vk::ImageLayout::eColorAttachmentOptimal, proxy_restore_layout,
                vk::PipelineStageFlagBits2::eAllCommands,
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eMemoryRead);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &restore});
        }
    });
    const u64 exec_tick = scheduler_.CurrentTick();
    slot.last_used_tick = std::max(slot.last_used_tick, exec_tick);
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    return true;
}

VkRtRestirDiPass::SelfTestReport VkRtRestirDiPass::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!hw_supported_) {
        rep.skipped_no_hw_rt = true;
        rep.passed = true;
        return rep;
    }
    if (!EnsureInitialized()) {
        rep.failure_reason = "EnsureInitialized() failed";
        return rep;
    }

    constexpr u32 kW = 64u;
    constexpr u32 kH = 64u;
    if (!EnsureTargets(kW, kH)) {
        rep.failure_reason = "EnsureTargets(64, 64) failed";
        return rep;
    }
    rep.vram_while_active_bytes = TotalAllocatedVramBytes();

    const vk::Device dev = instance_.GetDevice();

    // Build a synthetic opaque blocker wall at X = 0.0 (blocking light on +X from reaching -X pixels!)
    // Camera at (0, 2, -6) looking along +Z at floor plane Y = 0 (Z = 0), proj_x = 1, proj_y = -1.
    // Wait: simpler & 100% deterministic:
    //   - Camera at (0, 0, 0) looking along +Z (`view = Identity`, `inv_view = Identity`),
    //     flat wall at Z = 4.0 facing -Z (`N = (0, 0, -1)`), `proj = (1.0, -1.0, 1.0, -0.1)` ->
    //     `d = 1.0 - 0.1 / 4.0 = 0.975`, screen X in [-4, +4], Y in [-4, +4]!
    //   - Emissive glowing sphere + triangle light on the RIGHT side at `(3.0, 0.0, 2.0)`!
    //   - Opaque vertical blocker wall in TLAS at `X = 0.0`, `Z in [0.5, 4.5]`, `Y in [-5, 5]`!
    //   - Pixels on RIGHT half (`X > +0.5`, `px.x > 20`) have direct unoccluded line of sight to `(3,0,2)` -> BRIGHT!
    //   - Pixels on LEFT half (`X < -0.5`, `px.x < 12`) are blocked by the `X = 0` wall -> DARK!
    struct Vtx {
        float p[3];
    };
    const std::array<Vtx, 6> wall_verts{{
        {{0.0f, -5.0f, 0.5f}},
        {{0.0f, 5.0f, 0.5f}},
        {{0.0f, 5.0f, 4.5f}},
        {{0.0f, -5.0f, 0.5f}},
        {{0.0f, 5.0f, 4.5f}},
        {{0.0f, -5.0f, 4.5f}},
    }};

    OwnedBuffer vb = CreateOwnedBuffer(
        sizeof(wall_verts),
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress |
            vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
        "RT:RestirTestVB", /*host_visible=*/true);
    OwnedBuffer blas_buf{};
    OwnedBuffer tlas_buf{};
    OwnedBuffer scratch_buf{};
    OwnedBuffer inst_buf{};
    OwnedBuffer meta_buf{};
    OwnedBuffer em_hdr_buf{};
    OwnedBuffer em_lights_buf{};
    OwnedBuffer em_cdf_buf{};
    OwnedBuffer diff_rb_buf{};
    vk::UniqueAccelerationStructureKHR blas{};
    vk::UniqueAccelerationStructureKHR tlas{};
    OwnedImage depth_img{};
    OwnedImage nrm_img{};
    OwnedImage mat_img{};
    OwnedImage hdr_img{};

    auto cleanup = [&]() {
        scheduler_.Finish();
        tlas.reset();
        blas.reset();
        DestroyOwnedImageNow(depth_img);
        DestroyOwnedImageNow(nrm_img);
        DestroyOwnedImageNow(mat_img);
        DestroyOwnedImageNow(hdr_img);
        DestroyOwnedBufferNow(vb);
        DestroyOwnedBufferNow(blas_buf);
        DestroyOwnedBufferNow(tlas_buf);
        DestroyOwnedBufferNow(scratch_buf);
        DestroyOwnedBufferNow(inst_buf);
        DestroyOwnedBufferNow(meta_buf);
        DestroyOwnedBufferNow(em_hdr_buf);
        DestroyOwnedBufferNow(em_lights_buf);
        DestroyOwnedBufferNow(em_cdf_buf);
        DestroyOwnedBufferNow(diff_rb_buf);
    };

    if (!vb.handle || !vb.mapped) {
        cleanup();
        rep.failure_reason = "Failed to allocate blocker VB";
        return rep;
    }
    std::memcpy(vb.mapped, wall_verts.data(), sizeof(wall_verts));
    const u64 vb_bda = dev.getBufferAddress({.buffer = vk::Buffer{vb.handle}});

    // Build BLAS
    const vk::AccelerationStructureGeometryTrianglesDataKHR tri_data{
        .vertexFormat = vk::Format::eR32G32B32Sfloat,
        .vertexData = {.deviceAddress = vb_bda},
        .vertexStride = sizeof(Vtx),
        .maxVertex = 5u,
        .indexType = vk::IndexType::eNoneKHR,
    };
    const vk::AccelerationStructureGeometryKHR blas_geo{
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {.triangles = tri_data},
        .flags = vk::GeometryFlagBitsKHR::eOpaque,
    };
    const vk::AccelerationStructureBuildGeometryInfoKHR blas_bgi{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &blas_geo,
    };
    const u32 prim_cnt = 2u;
    const auto blas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, blas_bgi, prim_cnt);
    blas_buf = CreateOwnedBuffer(
        blas_sz.accelerationStructureSize,
        vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        "RT:RestirTestBLAS", /*host_visible=*/false);
    blas = Check<"create test BLAS">(dev.createAccelerationStructureKHRUnique({
        .buffer = vk::Buffer{blas_buf.handle},
        .size = blas_sz.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
    }));
    const u64 blas_addr = dev.getAccelerationStructureAddressKHR({.accelerationStructure = *blas});

    VkAccelerationStructureInstanceKHR inst{};
    inst.transform.matrix[0][0] = 1.0f;
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.instanceCustomIndex = 0u;
    inst.mask = 0x01u; // RT_MASK_STATIC_OPAQUE
    inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                 VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
    inst.accelerationStructureReference = blas_addr;

    inst_buf = CreateOwnedBuffer(
        sizeof(inst),
        vk::BufferUsageFlagBits::eShaderDeviceAddress |
            vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
        "RT:RestirTestInst", /*host_visible=*/true);
    std::memcpy(inst_buf.mapped, &inst, sizeof(inst));
    const u64 inst_bda = dev.getBufferAddress({.buffer = vk::Buffer{inst_buf.handle}});

    const vk::AccelerationStructureGeometryKHR tlas_geo{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {.instances = {.arrayOfPointers = VK_FALSE, .data = {.deviceAddress = inst_bda}}},
    };
    const vk::AccelerationStructureBuildGeometryInfoKHR tlas_bgi{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &tlas_geo,
    };
    const u32 inst_cnt = 1u;
    const auto tlas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, tlas_bgi, inst_cnt);
    tlas_buf = CreateOwnedBuffer(
        tlas_sz.accelerationStructureSize,
        vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        "RT:RestirTestTLAS", /*host_visible=*/false);
    tlas = Check<"create test TLAS">(dev.createAccelerationStructureKHRUnique({
        .buffer = vk::Buffer{tlas_buf.handle},
        .size = tlas_sz.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
    }));

    const u64 scratch_sz = std::max(blas_sz.buildScratchSize, tlas_sz.buildScratchSize) + 256u;
    scratch_buf = CreateOwnedBuffer(
        scratch_sz,
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress,
        "RT:RestirTestScratch", /*host_visible=*/false);
    const u64 scratch_bda =
        (dev.getBufferAddress({.buffer = vk::Buffer{scratch_buf.handle}}) + 255ull) & ~255ull;

    // Build synthetic emissive light pool (1 bright warm sphere at (3.0, 0.0, 2.0) + 1 glowing tri).
    RtInstanceMeta meta{};
    meta.vb_bda = vb_bda;
    meta.vb_stride = static_cast<u16>(sizeof(Vtx));
    meta.max_vertex = 5u;
    meta_buf = CreateOwnedBuffer(sizeof(meta), vk::BufferUsageFlagBits::eStorageBuffer,
                                 "RT:RestirTestMeta", /*host_visible=*/true);
    std::memcpy(meta_buf.mapped, &meta, sizeof(meta));

    std::array<GpuEmissiveLight, 2> em_lights{};
    {
        // Light 0 (mesh_tri_count=1): glowing stained-glass triangle at (2.8, 0.5, 2.0) —
        // MUST precede sphere emitters, matching `rt_emissive_build_cdf.comp` buffer layout!
        const float area = 0.5f;
        const float fl = ComputeTriangleEmissiveFlux(4.0f, 6.0f, 10.0f, area, true);
        em_lights[0].v0_or_center[0] = 2.5f;
        em_lights[0].v0_or_center[1] = 0.0f;
        em_lights[0].v0_or_center[2] = 2.0f;
        em_lights[0].v0_or_center[3] = area;
        em_lights[0].e1_or_dir[0] = 1.0f;
        em_lights[0].e1_or_dir[3] = fl;
        em_lights[0].e2_or_ext[1] = 1.0f;
        em_lights[0].e2_or_ext[3] =
            std::bit_cast<float>(PackRtEmissiveFlags(false, kRtEmissiveSourceMesh, true));
        em_lights[0].radiance_nrm[0] = 4.0f;
        em_lights[0].radiance_nrm[1] = 6.0f;
        em_lights[0].radiance_nrm[2] = 10.0f;
        em_lights[0].radiance_nrm[3] = std::bit_cast<float>(PackOctNormal16(0.0f, 0.0f, 1.0f));
    }
    {
        // Light 1 (fire_count=1): glowing fire/lantern sphere at (3.0, 0.0, 2.0)
        const float r = 0.25f;
        const float hh = 0.15f;
        const float fl = ComputeSphereEmissiveFlux(8.0f, 5.0f, 2.0f, r, hh);
        em_lights[1].v0_or_center[0] = 3.0f;
        em_lights[1].v0_or_center[1] = 0.0f;
        em_lights[1].v0_or_center[2] = 2.0f;
        em_lights[1].v0_or_center[3] = r;
        em_lights[1].e1_or_dir[1] = 1.0f;
        em_lights[1].e1_or_dir[3] = fl;
        em_lights[1].e2_or_ext[1] = hh;
        em_lights[1].e2_or_ext[3] =
            std::bit_cast<float>(PackRtEmissiveFlags(true, kRtEmissiveSourceFirePlume, false));
        em_lights[1].radiance_nrm[0] = 8.0f;
        em_lights[1].radiance_nrm[1] = 5.0f;
        em_lights[1].radiance_nrm[2] = 2.0f;
    }
    const float total_flux = em_lights[0].e1_or_dir[3] + em_lights[1].e1_or_dir[3];
    const std::array<float, 2> em_cdf{em_lights[0].e1_or_dir[3] / total_flux, 1.0f};
    GpuEmissiveHeader em_hdr{};
    em_hdr.total_count = 2u;
    em_hdr.mesh_tri_count = 1u;
    em_hdr.fire_count = 1u;
    em_hdr.total_flux = total_flux;
    em_hdr.cdf_count = 2u;
    em_hdr.flags = 1u;

    em_hdr_buf = CreateOwnedBuffer(sizeof(em_hdr), vk::BufferUsageFlagBits::eStorageBuffer,
                                   "RT:RestirTestEmHdr", /*host_visible=*/true);
    em_lights_buf = CreateOwnedBuffer(sizeof(em_lights), vk::BufferUsageFlagBits::eStorageBuffer,
                                      "RT:RestirTestEmLights", /*host_visible=*/true);
    em_cdf_buf = CreateOwnedBuffer(sizeof(em_cdf), vk::BufferUsageFlagBits::eStorageBuffer,
                                   "RT:RestirTestEmCdf", /*host_visible=*/true);
    std::memcpy(em_hdr_buf.mapped, &em_hdr, sizeof(em_hdr));
    std::memcpy(em_lights_buf.mapped, em_lights.data(), sizeof(em_lights));
    std::memcpy(em_cdf_buf.mapped, em_cdf.data(), sizeof(em_cdf));

    depth_img = CreateOwnedImage(kW, kH, vk::Format::eR32Sfloat, "RT:RestirTestDepth");
    nrm_img = CreateOwnedImage(kW, kH, vk::Format::eR8G8B8A8Unorm, "RT:RestirTestNorm");
    mat_img = CreateOwnedImage(kW, kH, vk::Format::eR8G8B8A8Unorm, "RT:RestirTestMat");
    hdr_img = CreateOwnedImage(kW, kH, vk::Format::eR16G16B16A16Sfloat, "RT:RestirTestHdr");
    diff_rb_buf = CreateOwnedBuffer(
        static_cast<u64>(half_w_) * static_cast<u64>(half_h_) * sizeof(u32),
        vk::BufferUsageFlagBits::eTransferDst, "RT:RestirTestDiffRB", /*host_visible=*/true);

    // Build BLAS + TLAS and clear synthetic G-Buffer textures (Z=4.0 -> depth=0.975, N=(0,0,-1) -> (0.5,0.5,0.0)).
    vk::AccelerationStructureBuildGeometryInfoKHR blas_rec = blas_bgi;
    blas_rec.dstAccelerationStructure = *blas;
    blas_rec.scratchData.deviceAddress = scratch_bda;
    const vk::AccelerationStructureBuildRangeInfoKHR blas_rng{prim_cnt, 0u, 0u, 0u};

    vk::AccelerationStructureBuildGeometryInfoKHR tlas_rec = tlas_bgi;
    tlas_rec.dstAccelerationStructure = *tlas;
    tlas_rec.scratchData.deviceAddress = scratch_bda;
    const vk::AccelerationStructureBuildRangeInfoKHR tlas_rng{inst_cnt, 0u, 0u, 0u};

    const vk::Image d_h = depth_img.img.image;
    const vk::Image n_h = nrm_img.img.image;
    const vk::Image m_h = mat_img.img.image;
    scheduler_.Record([=](vk::CommandBuffer cmd) {
        const auto* bp = &blas_rng;
        cmd.buildAccelerationStructuresKHR(1u, &blas_rec, &bp);
        const vk::MemoryBarrier2 mb{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb});
        const auto* tp = &tlas_rng;
        cmd.buildAccelerationStructuresKHR(1u, &tlas_rec, &tp);

        const std::array<vk::ImageMemoryBarrier2, 3> to_clr{{
            MakeImgBarrier(d_h, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(n_h, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(m_h, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferWrite),
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 3u, .pImageMemoryBarriers = to_clr.data()});

        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ClearColorValue d_clr{std::array<float, 4>{0.975f, 0.0f, 0.0f, 1.0f}};
        const vk::ClearColorValue n_clr{std::array<float, 4>{0.5f, 0.5f, 0.0f, 1.0f}};
        const vk::ClearColorValue m_clr{std::array<float, 4>{0.4f, 0.0f, 0.0f, 1.0f}};
        cmd.clearColorImage(d_h, vk::ImageLayout::eTransferDstOptimal, &d_clr, 1u, &rng);
        cmd.clearColorImage(n_h, vk::ImageLayout::eTransferDstOptimal, &n_clr, 1u, &rng);
        cmd.clearColorImage(m_h, vk::ImageLayout::eTransferDstOptimal, &m_clr, 1u, &rng);

        const std::array<vk::ImageMemoryBarrier2, 3> to_ro{{
            MakeImgBarrier(d_h, vk::ImageLayout::eTransferDstOptimal,
                           vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(n_h, vk::ImageLayout::eTransferDstOptimal,
                           vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(m_h, vk::ImageLayout::eTransferDstOptimal,
                           vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderSampledRead),
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 3u, .pImageMemoryBarriers = to_ro.data()});
    });
    scheduler_.Finish();

    // Unpack helper for VK_FORMAT_B10G11R11_UFLOAT_PACK32
    auto unpack_r11g11b10 = [](u32 word, float out_rgb[3]) {
        auto decode_uf = [](u32 bits, u32 mbits) -> float {
            const u32 e = bits >> mbits;
            const u32 m = bits & ((1u << mbits) - 1u);
            if (e == 0u) {
                return std::ldexp(static_cast<float>(m), -14 - static_cast<int>(mbits));
            }
            if (e == 31u) {
                return 0.0f;
            }
            return std::ldexp(1.0f + static_cast<float>(m) / static_cast<float>(1u << mbits),
                              static_cast<int>(e) - 15);
        };
        out_rgb[0] = decode_uf(word & 0x7FFu, 6u);
        out_rgb[1] = decode_uf((word >> 11u) & 0x7FFu, 6u);
        out_rgb[2] = decode_uf((word >> 22u) & 0x3FFu, 5u);
    };

    const vk::DescriptorSet set2_ds =
        (bindless_ && bindless_->IsAvailable()) ? bindless_->DescriptorSet() : fallback_set2_;
    const vk::AccelerationStructureKHR tlas_h = *tlas;
    const vk::Buffer dummy_b{dummy_ssbo_.handle};

    auto run_frame = [&](u32 fidx, float& out_lit, float& out_sh,
                         RtRestirDiGpuCounters& out_cnt) {
        const u32 prev_h = hist_idx_;
        const u32 cur_h = hist_idx_ ^ 1u;
        hist_idx_ = cur_h;
        auto& slot = ring_[fidx % kFramesInFlight];

        RtRestirDiUbo ubo{};
        ubo.cur_inv_view_row0[0] = 1.0f;
        ubo.cur_inv_view_row1[1] = 1.0f;
        ubo.cur_inv_view_row2[2] = 1.0f;
        ubo.cur_view_row0[0] = 1.0f;
        ubo.cur_view_row1[1] = 1.0f;
        ubo.cur_view_row2[2] = 1.0f;
        ubo.reproject_row0[0] = 1.0f;
        ubo.reproject_row1[1] = 1.0f;
        ubo.reproject_row2[2] = 1.0f;
        ubo.cur_proj[0] = 1.0f;
        ubo.cur_proj[1] = -1.0f;
        ubo.cur_proj[2] = 1.0f;
        ubo.cur_proj[3] = -0.1f;
        std::memcpy(ubo.prev_proj, ubo.cur_proj, 16u);
        ubo.inv_dims[0] = 1.0f / float(half_w_);
        ubo.inv_dims[1] = 1.0f / float(half_h_);
        ubo.inv_dims[2] = 1.0f / float(kW);
        ubo.inv_dims[3] = 1.0f / float(kH);
        ubo.dims[0] = half_w_;
        ubo.dims[1] = half_h_;
        ubo.dims[2] = kW;
        ubo.dims[3] = kH;
        ubo.ctrl0[0] = kRestirDiUboFlagHasEmissive | ((fidx > 0u) ? kRestirDiUboFlagHistValid : 0u);
        ubo.ctrl0[1] = fidx + 1u;
        ubo.ctrl0[2] = 16u;
        ubo.ctrl0[3] = 20u;
        ubo.cluster_depth[3] = 4.0f;
        ubo.tunings[0] = 1.0f;
        ubo.tunings[1] = 1.0f;
        ubo.tunings[2] = 64.0f;
        ubo.tunings[3] = 16.0f;
        std::memcpy(slot.ubo.mapped, &ubo, sizeof(ubo));

        const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
            .accelerationStructureCount = 1u, .pAccelerationStructures = &tlas_h};
        const vk::DescriptorBufferInfo meta_bi{vk::Buffer{meta_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo ubo_bi{vk::Buffer{slot.ubo.handle}, 0u, sizeof(ubo)};
        const vk::DescriptorBufferInfo em_h_bi{vk::Buffer{em_hdr_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo em_l_bi{vk::Buffer{em_lights_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo em_c_bi{vk::Buffer{em_cdf_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo dum_bi{dummy_b, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo pr_bi{vk::Buffer{reservoir_buf_[prev_h].handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo cr_bi{vk::Buffer{reservoir_buf_[cur_h].handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u, sizeof(RtRestirDiGpuCounters)};

        const vk::DescriptorImageInfo d_ii{VK_NULL_HANDLE, *depth_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo n_ii{VK_NULL_HANDLE, *nrm_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo m_ii{VK_NULL_HANDLE, *mat_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo gb_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gb_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dh_pr{VK_NULL_HANDLE, *diff_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sh_pr{VK_NULL_HANDLE, *spec_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dh_cg{VK_NULL_HANDLE, *diff_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo sh_cg{VK_NULL_HANDLE, *spec_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo dh_cr{VK_NULL_HANDLE, *diff_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sh_cr{VK_NULL_HANDLE, *spec_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dr_g{VK_NULL_HANDLE, *diff_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo dr_r{VK_NULL_HANDLE, *diff_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sr_g{VK_NULL_HANDLE, *spec_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo sr_r{VK_NULL_HANDLE, *spec_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dp_g{VK_NULL_HANDLE, *diff_ping_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo dp_r{VK_NULL_HANDLE, *diff_ping_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sp_g{VK_NULL_HANDLE, *spec_ping_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo sp_r{VK_NULL_HANDLE, *spec_ping_.view, vk::ImageLayout::eShaderReadOnlyOptimal};

        std::array<vk::WriteDescriptorSet, 74> ws{};
        u32 wn = 0u;
        auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorImageInfo* ii) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
        };
        auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorBufferInfo* bi) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
        };

        ws[wn++] = {.pNext = &as_w, .dstSet = slot.initial_set0, .dstBinding = 0u, .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.initial_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
        pb(slot.initial_set0, 2u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        pi(slot.initial_set0, 3u, vk::DescriptorType::eSampledImage, &d_ii);
        pi(slot.initial_set0, 4u, vk::DescriptorType::eSampledImage, &n_ii);
        pi(slot.initial_set0, 5u, vk::DescriptorType::eSampledImage, &m_ii);
        pi(slot.initial_set0, 6u, vk::DescriptorType::eSampledImage, &gb_pr);
        pi(slot.initial_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
        pb(slot.initial_set0, 8u, vk::DescriptorType::eStorageBuffer, &em_h_bi);
        pb(slot.initial_set0, 9u, vk::DescriptorType::eStorageBuffer, &em_l_bi);
        pb(slot.initial_set0, 10u, vk::DescriptorType::eStorageBuffer, &em_c_bi);
        pb(slot.initial_set0, 11u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pb(slot.initial_set0, 12u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pb(slot.initial_set0, 13u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pb(slot.initial_set0, 14u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pb(slot.initial_set0, 15u, vk::DescriptorType::eStorageBuffer, &pr_bi);
        pb(slot.initial_set0, 16u, vk::DescriptorType::eStorageBuffer, &cr_bi);
        pi(slot.initial_set0, 17u, vk::DescriptorType::eStorageImage, &gb_cg);
        pb(slot.initial_set0, 18u, vk::DescriptorType::eStorageBuffer, &st_bi);
        pi(slot.initial_set0, 19u, vk::DescriptorType::eSampledImage, &gb_pr);

        ws[wn++] = {.pNext = &as_w, .dstSet = slot.spatial_set0, .dstBinding = 0u, .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.spatial_set0, 1u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        pi(slot.spatial_set0, 2u, vk::DescriptorType::eSampledImage, &d_ii);
        pi(slot.spatial_set0, 3u, vk::DescriptorType::eSampledImage, &n_ii);
        pi(slot.spatial_set0, 4u, vk::DescriptorType::eSampledImage, &m_ii);
        pi(slot.spatial_set0, 5u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.spatial_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
        pb(slot.spatial_set0, 7u, vk::DescriptorType::eStorageBuffer, &cr_bi);
        pi(slot.spatial_set0, 8u, vk::DescriptorType::eStorageImage, &dr_g);
        pi(slot.spatial_set0, 9u, vk::DescriptorType::eStorageImage, &sr_g);
        pb(slot.spatial_set0, 10u, vk::DescriptorType::eStorageBuffer, &st_bi);

        pb(slot.temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        pi(slot.temporal_set0, 1u, vk::DescriptorType::eSampledImage, &dr_r);
        pi(slot.temporal_set0, 2u, vk::DescriptorType::eSampledImage, &sr_r);
        pi(slot.temporal_set0, 3u, vk::DescriptorType::eSampledImage, &dh_pr);
        pi(slot.temporal_set0, 4u, vk::DescriptorType::eSampledImage, &sh_pr);
        pi(slot.temporal_set0, 5u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.temporal_set0, 6u, vk::DescriptorType::eSampledImage, &gb_pr);
        pi(slot.temporal_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.temporal_set0, 8u, vk::DescriptorType::eStorageImage, &dh_cg);
        pi(slot.temporal_set0, 9u, vk::DescriptorType::eStorageImage, &sh_cg);
        pi(slot.temporal_set0, 10u, vk::DescriptorType::eSampledImage, &gb_pr);

        pb(slot.atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        pi(slot.atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &dh_cr);
        pi(slot.atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &sh_cr);
        pi(slot.atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &dp_g);
        pi(slot.atrous_set0[0], 6u, vk::DescriptorType::eStorageImage, &sp_g);

        pb(slot.atrous_set0[1], 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        pi(slot.atrous_set0[1], 1u, vk::DescriptorType::eSampledImage, &dp_r);
        pi(slot.atrous_set0[1], 2u, vk::DescriptorType::eSampledImage, &sp_r);
        pi(slot.atrous_set0[1], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.atrous_set0[1], 4u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.atrous_set0[1], 5u, vk::DescriptorType::eStorageImage, &dr_g);
        pi(slot.atrous_set0[1], 6u, vk::DescriptorType::eStorageImage, &sr_g);

        pb(slot.atrous_set0[2], 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        pi(slot.atrous_set0[2], 1u, vk::DescriptorType::eSampledImage, &dr_r);
        pi(slot.atrous_set0[2], 2u, vk::DescriptorType::eSampledImage, &sr_r);
        pi(slot.atrous_set0[2], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.atrous_set0[2], 4u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.atrous_set0[2], 5u, vk::DescriptorType::eStorageImage, &dp_g);
        pi(slot.atrous_set0[2], 6u, vk::DescriptorType::eStorageImage, &sp_g);

        dev.updateDescriptorSets(wn, ws.data(), 0u, nullptr);

        const std::array<vk::DescriptorSet, 3> isets{slot.initial_set0, empty_set1_, set2_ds};
        const vk::DescriptorSet sds = slot.spatial_set0;
        const vk::Buffer st_h{slot.stats_buf.handle};
        const vk::Buffer pr_h{reservoir_buf_[prev_h].handle};
        const u64 pr_sz = reservoir_buf_[prev_h].size_bytes;
        const vk::Buffer rb_h{diff_rb_buf.handle};
        const vk::Image gbc_i = gbuf_hist_[cur_h].img.image;
        const vk::Image gbp_i = gbuf_hist_[prev_h].img.image;
        const vk::Image dhc_i = diff_hist_[cur_h].img.image;
        const vk::Image dhp_i = diff_hist_[prev_h].img.image;
        const vk::Image shc_i = spec_hist_[cur_h].img.image;
        const vk::Image shp_i = spec_hist_[prev_h].img.image;
        const vk::Image dr_i = diff_raw_.img.image;
        const vk::Image sr_i = spec_raw_.img.image;
        const vk::Image dp_i = diff_ping_.img.image;
        const vk::Image sp_i = spec_ping_.img.image;
        const vk::ImageLayout gbc_old = gbuf_hist_[cur_h].layout;
        const vk::ImageLayout gbp_old = gbuf_hist_[prev_h].layout;
        const vk::ImageLayout dhc_old = diff_hist_[cur_h].layout;
        const vk::ImageLayout dhp_old = diff_hist_[prev_h].layout;
        const vk::ImageLayout shc_old = spec_hist_[cur_h].layout;
        const vk::ImageLayout shp_old = spec_hist_[prev_h].layout;
        const vk::ImageLayout dr_old = diff_raw_.layout;
        const vk::ImageLayout sr_old = spec_raw_.layout;
        const vk::ImageLayout dp_old = diff_ping_.layout;
        const vk::ImageLayout sp_old = spec_ping_.layout;

        gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        diff_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        spec_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        if (fidx == 0u) {
            gbuf_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            diff_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            spec_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        }
        diff_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        spec_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        diff_ping_.layout = vk::ImageLayout::eTransferSrcOptimal;
        spec_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;

        const vk::Pipeline ip = *initial_pipe_;
        const vk::PipelineLayout ipl = *initial_pipe_layout_;
        const vk::Pipeline sp_pipe = *spatial_pipe_;
        const vk::PipelineLayout spl = *spatial_pipe_layout_;
        const vk::Pipeline tp = *temporal_pipe_;
        const vk::PipelineLayout tpl = *temporal_pipe_layout_;
        const vk::DescriptorSet tds = slot.temporal_set0;
        const vk::Pipeline ap = *atrous_pipe_;
        const vk::PipelineLayout apl = *atrous_pipe_layout_;
        const std::array<vk::DescriptorSet, 3> ads = slot.atrous_set0;
        const u32 gx = (half_w_ + 7u) >> 3u;
        const u32 gy = (half_h_ + 7u) >> 3u;
        const u32 hw_c = half_w_;
        const u32 hh_c = half_h_;

        scheduler_.Record([=](vk::CommandBuffer cmd) {
            const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
            const auto cs_wr = vk::AccessFlagBits2::eShaderStorageWrite;
            const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
            cmd.fillBuffer(st_h, 0u, sizeof(RtRestirDiGpuCounters), 0u);
            if (fidx == 0u) {
                cmd.fillBuffer(pr_h, 0u, pr_sz, 0u);
            }
            std::array<vk::ImageMemoryBarrier2, 4> b0{};
            u32 n0 = 0u;
            b0[n0++] = MakeImgBarrier(gbc_i, gbc_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
            if (fidx == 0u) {
                b0[n0++] = MakeImgBarrier(gbp_i, gbp_old, vk::ImageLayout::eShaderReadOnlyOptimal,
                                          cs_st, cs_rd);
                b0[n0++] = MakeImgBarrier(dhp_i, dhp_old, vk::ImageLayout::eShaderReadOnlyOptimal,
                                          cs_st, cs_rd);
                b0[n0++] = MakeImgBarrier(shp_i, shp_old, vk::ImageLayout::eShaderReadOnlyOptimal,
                                          cs_st, cs_rd);
            }
            const vk::MemoryBarrier2 mb0{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eShaderWrite |
                                 vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb0,
                                  .imageMemoryBarrierCount = n0, .pImageMemoryBarriers = b0.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, ip);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, ipl, 0u, 3u, isets.data(), 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 3> b1{{
                MakeImgBarrier(gbc_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(dr_i, dr_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
                MakeImgBarrier(sr_i, sr_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            const vk::MemoryBarrier2 mb1{.srcStageMask = cs_st, .srcAccessMask = cs_wr,
                                         .dstStageMask = cs_st, .dstAccessMask = cs_wr | vk::AccessFlagBits2::eShaderStorageRead};
            cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb1,
                                  .imageMemoryBarrierCount = 3u, .pImageMemoryBarriers = b1.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, sp_pipe);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, spl, 0u, 1u, &sds, 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 4> bt0{{
                MakeImgBarrier(dr_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(sr_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(dhc_i, dhc_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
                MakeImgBarrier(shc_i, shc_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = bt0.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, tp);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tpl, 0u, 1u, &tds, 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 4> b2{{
                MakeImgBarrier(dhc_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(shc_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(dp_i, dp_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
                MakeImgBarrier(sp_i, sp_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = b2.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, ap);
            const RtRestirDiAtrousPush p0{1, 0u, 1.55f, 48.0f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, apl, 0u, 1u, &ads[0], 0u, nullptr);
            cmd.pushConstants(apl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p0), &p0);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 4> b3{{
                MakeImgBarrier(dp_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(sp_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(dr_i, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs_st, cs_wr),
                MakeImgBarrier(sr_i, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = b3.data()});

            const RtRestirDiAtrousPush p1{2, 1u, 1.25f, 48.0f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, apl, 0u, 1u, &ads[1], 0u, nullptr);
            cmd.pushConstants(apl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p1), &p1);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 4> b3b{{
                MakeImgBarrier(dr_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(sr_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(dp_i, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs_st, cs_wr),
                MakeImgBarrier(sp_i, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = b3b.data()});

            const RtRestirDiAtrousPush p2{4, 2u, 1.00f, 48.0f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, apl, 0u, 1u, &ads[2], 0u, nullptr);
            cmd.pushConstants(apl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p2), &p2);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 2> b4{{
                MakeImgBarrier(dp_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eTransferSrcOptimal,
                               vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead),
                MakeImgBarrier(sp_i, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                               cs_st, cs_rd),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = b4.data()});

            const vk::BufferImageCopy bic{
                .bufferOffset = 0u,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                .imageExtent = {hw_c, hh_c, 1u},
            };
            cmd.copyImageToBuffer(dp_i, vk::ImageLayout::eTransferSrcOptimal, rb_h, 1u, &bic);
        });
        scheduler_.Finish();

        if (!slot.stats_buf.is_coherent) {
            vmaInvalidateAllocation(instance_.GetAllocator(), slot.stats_buf.alloc, 0u,
                                    sizeof(RtRestirDiGpuCounters));
        }
        std::memcpy(&out_cnt, slot.stats_buf.mapped, sizeof(out_cnt));

        if (!diff_rb_buf.is_coherent) {
            vmaInvalidateAllocation(instance_.GetAllocator(), diff_rb_buf.alloc, 0u,
                                    diff_rb_buf.size_bytes);
        }
        const auto* px_words = static_cast<const u32*>(diff_rb_buf.mapped);
        double lit_sum = 0.0;
        u32 lit_n = 0u;
        double sh_sum = 0.0;
        u32 sh_n = 0u;
        for (u32 y = 8u; y < half_h_ - 8u; ++y) {
            for (u32 x = 2u; x < half_w_ - 2u; ++x) {
                float rgb[3]{};
                unpack_r11g11b10(px_words[y * half_w_ + x], rgb);
                const float lum = RtEmissiveLuminance(rgb[0], rgb[1], rgb[2]);
                if (x <= 10u) {
                    sh_sum += lum;
                    ++sh_n;
                } else if (x >= 22u) {
                    lit_sum += lum;
                    ++lit_n;
                }
            }
        }
        out_lit = (lit_n > 0u) ? static_cast<float>(lit_sum / double(lit_n)) : 0.0f;
        out_sh = (sh_n > 0u) ? static_cast<float>(sh_sum / double(sh_n)) : 0.0f;
    };

    RtRestirDiGpuCounters cnt0{}, cnt1{}, cnt2{};
    float f0_lit = 0.0f, f0_sh = 0.0f;
    float f1_lit = 0.0f, f1_sh = 0.0f;
    float f2_lit = 0.0f, f2_sh = 0.0f;
    run_frame(0u, f0_lit, f0_sh, cnt0);
    run_frame(1u, f1_lit, f1_sh, cnt1);

    // Regression test for Off -> On toggle: deferred release must cleanly reinitialize UBOs & targets!
    ReleaseDisabledTargets(/*wait_idle=*/false);
    scheduler_.Finish();
    DrainDeferredDeletions(/*force_all=*/true);
    if (!EnsureInitialized() || !EnsureTargets(kW, kH)) {
        cleanup();
        rep.failure_reason = "Re-enable after ReleaseDisabledTargets(false) failed";
        return rep;
    }
    run_frame(0u, f2_lit, f2_sh, cnt2);

    rep.traced_rays = cnt0.traced_rays + cnt1.traced_rays;
    rep.visible_rays = cnt0.visible_rays + cnt1.visible_rays;
    rep.emissive_wins = cnt1.emissive_wins;
    rep.lit_luma = f0_lit;
    rep.shadowed_luma = f1_sh;
    rep.frame2_lit_luma = f1_lit;

    cleanup();
    ReleaseDisabledTargets(/*wait_idle=*/true);
    rep.vram_after_release_bytes = TotalAllocatedVramBytes();

    if (!(f2_lit > 0.05f) || f2_sh > f2_lit * 0.15f) {
        rep.failure_reason = "Post-toggle re-enable frame failed (lit=" + std::to_string(f2_lit) +
                             ", sh=" + std::to_string(f2_sh) + ")";
        return rep;
    }

    if (rep.traced_rays == 0u || rep.visible_rays == 0u || rep.emissive_wins == 0u) {
        rep.failure_reason = "ReSTIR DI traced/visible/emissive counters were 0";
        return rep;
    }
    if (!(rep.lit_luma > 0.05f) || !(rep.frame2_lit_luma > 0.05f)) {
        rep.failure_reason = "Lit region irradiance too dim (lit=" + std::to_string(rep.lit_luma) +
                             ", f2=" + std::to_string(rep.frame2_lit_luma) + ")";
        return rep;
    }
    if (rep.shadowed_luma > rep.frame2_lit_luma * 0.15f) {
        rep.failure_reason = "Blocker wall shadow leaked (shadowed=" +
                             std::to_string(rep.shadowed_luma) +
                             ", lit=" + std::to_string(rep.frame2_lit_luma) + ")";
        return rep;
    }
    if (rep.vram_after_release_bytes != 0u) {
        rep.failure_reason = "VRAM after release was non-zero";
        return rep;
    }
    rep.passed = true;
    return rep;
}

} // namespace Vulkan

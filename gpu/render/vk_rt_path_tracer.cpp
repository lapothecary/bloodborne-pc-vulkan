// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3B (v1.3.9-beta): Unified Multi-Bounce Path Tracer + ReSTIR GI (`VkPathTracerPass`).
#include "render/vk_rt_path_tracer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/rt_pt_composite_frag.h"
#include "bbgpu/shaders/rt_pt_denoise_atrous_comp.h"
#include "bbgpu/shaders/rt_pt_denoise_temporal_comp.h"
#include "bbgpu/shaders/rt_pt_restir_gi_spatial_comp.h"
#include "bbgpu/shaders/rt_pt_restir_gi_temporal_comp.h"
#include "bbgpu/shaders/rt_pt_trace_comp.h"
#include "bbgpu/shaders/rt_pt_trace_omm2_comp.h"
#include "bbgpu/shaders/rt_pt_trace_spec_comp.h"
#include "bbgpu/shaders/rt_pt_trace_spec_omm2_comp.h"
#include "common/logging/log.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_hash_grid.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"

namespace Vulkan {

namespace {

std::mutex g_rt_pt_stats_mutex;
RtPathTracerStatsSnapshot g_rt_pt_stats{};

vk::UniqueShaderModule CreateShaderMod(vk::Device dev, const u32* words, size_t byte_size) {
    auto [res, mod] = dev.createShaderModuleUnique(vk::ShaderModuleCreateInfo{
        .codeSize = byte_size,
        .pCode = words,
    });
    if (res != vk::Result::eSuccess) {
        return {};
    }
    return std::move(mod);
}

vk::ImageMemoryBarrier2 MakeImgBarrier(vk::Image img, vk::ImageLayout old_l, vk::ImageLayout new_l,
                                       vk::PipelineStageFlags2 dst_st, vk::AccessFlags2 dst_ac) {
    vk::PipelineStageFlags2 src_st = vk::PipelineStageFlagBits2::eTopOfPipe;
    vk::AccessFlags2 src_ac = vk::AccessFlagBits2::eNone;
    if (old_l == vk::ImageLayout::eGeneral) {
        src_st = vk::PipelineStageFlagBits2::eComputeShader;
        src_ac =
            vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eShaderStorageRead;
    } else if (old_l == vk::ImageLayout::eShaderReadOnlyOptimal) {
        src_st = vk::PipelineStageFlagBits2::eComputeShader |
                 vk::PipelineStageFlagBits2::eFragmentShader;
        src_ac = vk::AccessFlagBits2::eShaderSampledRead;
    } else if (old_l == vk::ImageLayout::eColorAttachmentOptimal) {
        src_st = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        src_ac = vk::AccessFlagBits2::eColorAttachmentWrite;
    } else if (old_l == vk::ImageLayout::eTransferSrcOptimal) {
        src_st = vk::PipelineStageFlagBits2::eTransfer;
        src_ac = vk::AccessFlagBits2::eTransferRead;
    } else if (old_l == vk::ImageLayout::eTransferDstOptimal) {
        src_st = vk::PipelineStageFlagBits2::eTransfer;
        src_ac = vk::AccessFlagBits2::eTransferWrite;
    }
    return vk::ImageMemoryBarrier2{
        .srcStageMask = src_st,
        .srcAccessMask = src_ac,
        .dstStageMask = dst_st,
        .dstAccessMask = dst_ac,
        .oldLayout = old_l,
        .newLayout = new_l,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    };
}

} // namespace

VkPathTracerPass::VkPathTracerPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                                   VkRtAccelManager& rt_accel, VkRtRadianceHashGrid* rt_hash_grid,
                                   BindlessRegistry* bindless, PipelineCache* pipeline_cache)
    : instance_(instance), scheduler_(scheduler), runtime_(runtime), rt_accel_(rt_accel),
      rt_hash_grid_(rt_hash_grid), bindless_(bindless), pipeline_cache_(pipeline_cache) {
    hw_supported_ = rt_accel_.IsHardwareSupported();
    const auto props = instance_.GetPhysicalDevice().getProperties();
    timestamp_period_ns_ = static_cast<double>(props.limits.timestampPeriod);
    stats_.hw_supported = hw_supported_;
    PublishStats();
}

VkPathTracerPass::~VkPathTracerPass() {
    ReleaseDisabledTargets(/*wait_idle=*/true);
    DrainDeferredDeletions(/*force_all=*/true);
    DestroyOwnedBufferNow(fallback_mat_buf_);
    DestroyOwnedBufferNow(dummy_ssbo_);
    DestroyOwnedImageNow(dummy_rgba_img_);
    stats_.active = false;
    stats_.vram_bytes = 0u;
    PublishStats();
}

bool VkPathTracerPass::IsHardwareSupported() const noexcept {
    return hw_supported_;
}

void VkPathTracerPass::OnFrameStart() noexcept {
    ran_this_frame_ = false;
}

RtPathTracerStatsSnapshot VkPathTracerPass::SnapshotStatsGlobal() noexcept {
    std::lock_guard<std::mutex> lk(g_rt_pt_stats_mutex);
    return g_rt_pt_stats;
}

void VkPathTracerPass::PublishStats() const noexcept {
    std::lock_guard<std::mutex> lk(g_rt_pt_stats_mutex);
    g_rt_pt_stats = stats_;
}

VkPathTracerPass::OwnedBuffer VkPathTracerPass::CreateOwnedBuffer(
    u64 size_bytes, vk::BufferUsageFlags usage, const char* debug_name, bool host_visible,
    bool track_vram) {
    OwnedBuffer out{};
    const u64 aligned = std::max<u64>(size_bytes, 64u);
    const VkBufferCreateInfo bci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = aligned,
        .usage = static_cast<VkBufferUsageFlags>(usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (host_visible) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else {
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }
    VmaAllocationInfo ainfo{};
    const VkResult res =
        vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle, &out.alloc, &ainfo);
    if (res != VK_SUCCESS || !out.handle) {
        LOG_ERROR(Render_Vulkan, "[RtPathTracer] vmaCreateBuffer({}) {} B failed (rc={})",
                  debug_name, aligned, static_cast<int>(res));
        return {};
    }
    out.size_bytes = track_vram ? aligned : 0u;
    out.mapped = ainfo.pMappedData;
    if (host_visible) {
        VkMemoryPropertyFlags mflags = 0;
        vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mflags);
        out.is_coherent = (mflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    if (debug_name) {
        SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    }
    if (track_vram) {
        total_vram_bytes_ += aligned;
    }
    return out;
}

VkPathTracerPass::OwnedImage VkPathTracerPass::CreateOwnedImage(u32 width, u32 height,
                                                                vk::Format fmt,
                                                                const char* debug_name,
                                                                bool track_vram) {
    OwnedImage out{};
    const u32 w = std::max(width, 1u);
    const u32 h = std::max(height, 1u);
    const vk::ImageCreateInfo ici{
        .imageType = vk::ImageType::e2D,
        .format = fmt,
        .extent = {w, h, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const vk::Device dev = instance_.GetDevice();
    out.img = VideoCore::HostImage(dev, instance_.GetAllocator());
    out.img.Create(ici);
    if (!out.img.image) {
        LOG_ERROR(Render_Vulkan, "[RtPathTracer] HostImage::Create({}) {}x{} failed",
                  debug_name ? debug_name : "?", w, h);
        return {};
    }
    if (debug_name) {
        SetObjectName(dev, out.img.image, debug_name);
    }
    auto [vr, view] = dev.createImageViewUnique(vk::ImageViewCreateInfo{
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    });
    if (vr != vk::Result::eSuccess) {
        out.img.Destroy();
        return {};
    }
    out.view = std::move(view);
    out.width = w;
    out.height = h;
    out.format = fmt;
    out.layout = vk::ImageLayout::eUndefined;
    const u64 bpp = 8ull; // Both R16G16B16A16Sfloat and R32G32Uint are 8 B/px
    out.size_bytes = track_vram ? (static_cast<u64>(w) * static_cast<u64>(h) * bpp) : 0u;
    if (track_vram) {
        total_vram_bytes_ += out.size_bytes;
    }
    return out;
}

void VkPathTracerPass::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle && b.alloc) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
        if (total_vram_bytes_ >= b.size_bytes) {
            total_vram_bytes_ -= b.size_bytes;
        } else {
            total_vram_bytes_ = 0u;
        }
    }
    b = {};
}

void VkPathTracerPass::DestroyOwnedImageNow(OwnedImage& im) noexcept {
    im.view.reset();
    if (im.img.image) {
        im.img.Destroy();
        if (total_vram_bytes_ >= im.size_bytes) {
            total_vram_bytes_ -= im.size_bytes;
        } else {
            total_vram_bytes_ = 0u;
        }
    }
    im = {};
}

void VkPathTracerPass::RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b) {
    if (!b.handle) {
        b = {};
        return;
    }
    if (retire_tick == 0u || scheduler_.IsFree(retire_tick)) {
        DestroyOwnedBufferNow(b);
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.buffer = b;
    deferred_.push_back(std::move(item));
    b = {};
}

void VkPathTracerPass::RetireImageDeferred(u64 retire_tick, OwnedImage& im) {
    if (!im.img.image) {
        im = {};
        return;
    }
    if (retire_tick == 0u || scheduler_.IsFree(retire_tick)) {
        DestroyOwnedImageNow(im);
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.image = std::move(im);
    deferred_.push_back(std::move(item));
    im = {};
}

void VkPathTracerPass::RetireQueryPoolDeferred(u64 retire_tick, vk::UniqueQueryPool& qp) {
    if (!qp) {
        return;
    }
    if (retire_tick == 0u || scheduler_.IsFree(retire_tick)) {
        qp.reset();
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.query_pool = std::move(qp);
    deferred_.push_back(std::move(item));
}

void VkPathTracerPass::DrainDeferredDeletions(bool force_all) {
    while (!deferred_.empty()) {
        auto& front = deferred_.front();
        if (!force_all && front.retire_tick != 0u && !scheduler_.IsFree(front.retire_tick)) {
            break;
        }
        DestroyOwnedBufferNow(front.buffer);
        DestroyOwnedImageNow(front.image);
        front.query_pool.reset();
        deferred_.pop_front();
    }
}

void VkPathTracerPass::PollCompletedTimings() {
    const vk::Device dev = instance_.GetDevice();
    for (auto& slot : ring_) {
        if (!slot.timing_pending || slot.last_used_tick == 0u ||
            !scheduler_.IsFree(slot.last_used_tick)) {
            continue;
        }
        slot.timing_pending = false;

        if (slot.stats_buf.mapped) {
            constexpr u64 kStatsTotalBytes = 512u;
            constexpr u64 kStatsSpecOffset = 256u;
            if (!slot.stats_buf.is_coherent) {
                vmaInvalidateAllocation(instance_.GetAllocator(), slot.stats_buf.alloc, 0u,
                                        kStatsTotalBytes);
            }
            RtPathTracerGpuCounters c{};
            std::memcpy(&c, slot.stats_buf.mapped, sizeof(c));
            u32 spec_c[8]{};
            std::memcpy(spec_c, static_cast<const u8*>(slot.stats_buf.mapped) + kStatsSpecOffset,
                        sizeof(spec_c));
            stats_.diff_rays = c.diff_rays;
            stats_.spec_rays = c.spec_rays + spec_c[0];
            stats_.hash_hits = c.hash_hits + spec_c[1];
            stats_.hash_writes = c.hash_writes;
            stats_.sky_misses = c.sky_misses;
            stats_.spatial_confirm_rays = c.spatial_confirm_rays;
            stats_.bounce_shadow_rays = c.bounce_shadow_rays + spec_c[2];
        }

        if (slot.timing_pool) {
            std::array<u64, kQueriesPerFrame * 2u> qr{};
            const auto res = dev.getQueryPoolResults(
                *slot.timing_pool, 0u, kQueriesPerFrame, qr.size() * sizeof(u64), qr.data(),
                2u * sizeof(u64),
                vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
            if (res == vk::Result::eSuccess) {
                const double ns_to_ms = timestamp_period_ns_ * 1e-6;
                auto dt = [&](u32 a, u32 b) -> float {
                    if (qr[a * 2u + 1u] == 0u || qr[b * 2u + 1u] == 0u ||
                        qr[b * 2u] < qr[a * 2u]) {
                        return 0.0f;
                    }
                    return static_cast<float>(static_cast<double>(qr[b * 2u] - qr[a * 2u]) *
                                              ns_to_ms);
                };
                auto ema = [](float prev, float cur) -> float {
                    return (prev > 1e-4f) ? (prev * 0.85f + cur * 0.15f) : cur;
                };
                stats_.ms_trace = ema(stats_.ms_trace, dt(0u, 1u));
                stats_.ms_restir_temp = ema(stats_.ms_restir_temp, dt(2u, 3u));
                stats_.ms_restir_spat = ema(stats_.ms_restir_spat, dt(4u, 5u));
                stats_.ms_denoise_temp = ema(stats_.ms_denoise_temp, dt(6u, 7u));
                stats_.ms_denoise_atrous = ema(stats_.ms_denoise_atrous, dt(8u, 9u));
                stats_.ms_composite = ema(stats_.ms_composite, dt(10u, 11u));
            }
        }
    }
    stats_.vram_bytes = total_vram_bytes_;
    PublishStats();
}

void VkPathTracerPass::ProcessFrameMaintenance() {
    if (!hw_supported_) {
        return;
    }
    PollCompletedTimings();
    DrainDeferredDeletions(/*force_all=*/false);

    const int mode = BbSettings::EffectiveRtPathTracerMode();
    if (mode <= 0) {
        if (was_active_ || total_vram_bytes_ > 0u) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
            DrainDeferredDeletions(/*force_all=*/false);
        }
        was_active_ = false;
        stats_.active = false;
        stats_.mode = 0u;
        stats_.vram_bytes = total_vram_bytes_;
        PublishStats();
    }
}

void VkPathTracerPass::ReleaseDisabledTargets(bool wait_idle) {
    if (wait_idle) {
        scheduler_.Finish();
    }
    const u64 retire_tick = wait_idle ? 0u : last_submit_tick_;
    RetireBufferDeferred(retire_tick, gi_res_work_);
    RetireBufferDeferred(retire_tick, gi_res_hist_);
    RetireImageDeferred(retire_tick, raw_diff_);
    RetireImageDeferred(retire_tick, raw_spec_);
    RetireImageDeferred(retire_tick, diff_ping_);
    RetireImageDeferred(retire_tick, spec_ping_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire_tick, diff_hist_[i]);
        RetireImageDeferred(retire_tick, spec_hist_[i]);
        RetireImageDeferred(retire_tick, gbuf_hist_[i]);
    }
    for (auto& slot : ring_) {
        const u64 slot_tick = wait_idle ? 0u : std::max(retire_tick, slot.last_used_tick);
        RetireBufferDeferred(slot_tick, slot.ubo);
        RetireBufferDeferred(slot_tick, slot.stats_buf);
        RetireQueryPoolDeferred(slot_tick, slot.timing_pool);
        slot.timing_pending = false;
        slot.last_used_tick = 0u;
    }
    if (wait_idle) {
        DrainDeferredDeletions(/*force_all=*/true);
    }
    full_w_ = 0u;
    full_h_ = 0u;
    half_w_ = 0u;
    half_h_ = 0u;
    targets_primed_ = false;
    has_prev_cam_ = false;
    ran_this_frame_ = false;
    stats_.active = false;
    stats_.mode = 0u;
    stats_.vram_bytes = total_vram_bytes_;
    PublishStats();
}

bool VkPathTracerPass::EnsureFallbackResources() {
    if (dummy_ssbo_.handle && dummy_rgba_img_.view && fallback_set2_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    if (!dummy_ssbo_.handle) {
        dummy_ssbo_ = CreateOwnedBuffer(256u, vk::BufferUsageFlagBits::eStorageBuffer,
                                        "RTPT:DummySSBO", true, /*track_vram=*/false);
        if (!dummy_ssbo_.handle) {
            return false;
        }
        if (dummy_ssbo_.mapped) {
            std::memset(dummy_ssbo_.mapped, 0, 256u);
            if (!dummy_ssbo_.is_coherent) {
                vmaFlushAllocation(instance_.GetAllocator(), dummy_ssbo_.alloc, 0u, 256u);
            }
        }
    }
    if (!dummy_rgba_img_.view) {
        dummy_rgba_img_ = CreateOwnedImage(1u, 1u, vk::Format::eR16G16B16A16Sfloat,
                                           "RTPT:DummyRGBA", /*track_vram=*/false);
        if (!dummy_rgba_img_.view) {
            return false;
        }
        const vk::Image img_h = dummy_rgba_img_.img.image;
        scheduler_.Record([img_h](vk::CommandBuffer cmd) {
            const auto b_dst = MakeImgBarrier(img_h, vk::ImageLayout::eUndefined,
                                              vk::ImageLayout::eTransferDstOptimal,
                                              vk::PipelineStageFlagBits2::eTransfer,
                                              vk::AccessFlagBits2::eTransferWrite);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b_dst});
            const vk::ClearColorValue zc{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            cmd.clearColorImage(img_h, vk::ImageLayout::eTransferDstOptimal, &zc, 1u, &rng);
            const auto b_ro = MakeImgBarrier(img_h, vk::ImageLayout::eTransferDstOptimal,
                                             vk::ImageLayout::eShaderReadOnlyOptimal,
                                             vk::PipelineStageFlagBits2::eComputeShader |
                                                 vk::PipelineStageFlagBits2::eFragmentShader,
                                             vk::AccessFlagBits2::eShaderSampledRead);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b_ro});
        });
        dummy_rgba_img_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    if (!fallback_set2_) {
        fallback_mat_buf_ = CreateOwnedBuffer(256u, vk::BufferUsageFlagBits::eStorageBuffer,
                                              "RTPT:FallbackMat", true, /*track_vram=*/false);
        if (!fallback_mat_buf_.handle) {
            return false;
        }
        if (fallback_mat_buf_.mapped) {
            std::memset(fallback_mat_buf_.mapped, 0, 256u);
            if (!fallback_mat_buf_.is_coherent) {
                vmaFlushAllocation(instance_.GetAllocator(), fallback_mat_buf_.alloc, 0u, 256u);
            }
        }
        const std::array<vk::DescriptorSetLayoutBinding, 3> b2{{
            {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
            {1u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
            {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        }};
        auto [lr, dsl] = dev.createDescriptorSetLayoutUnique({
            .bindingCount = static_cast<u32>(b2.size()),
            .pBindings = b2.data(),
        });
        if (lr != vk::Result::eSuccess) {
            return false;
        }
        fallback_set2_dsl_ = std::move(dsl);
        const std::array<vk::DescriptorPoolSize, 3> ps{{
            {vk::DescriptorType::eSampledImage, 1u},
            {vk::DescriptorType::eSampler, 1u},
            {vk::DescriptorType::eStorageBuffer, 1u},
        }};
        auto [pr, pool] = dev.createDescriptorPoolUnique({
            .maxSets = 1u,
            .poolSizeCount = static_cast<u32>(ps.size()),
            .pPoolSizes = ps.data(),
        });
        if (pr != vk::Result::eSuccess) {
            return false;
        }
        fallback_set2_pool_ = std::move(pool);
        const vk::DescriptorSetLayout dsl_h = *fallback_set2_dsl_;
        auto [ar, sets] = dev.allocateDescriptorSets({
            .descriptorPool = *fallback_set2_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &dsl_h,
        });
        if (ar != vk::Result::eSuccess || sets.empty()) {
            return false;
        }
        fallback_set2_ = sets[0];
        const vk::DescriptorImageInfo ii{VK_NULL_HANDLE, *dummy_rgba_img_.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo si{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorBufferInfo bi{vk::Buffer{fallback_mat_buf_.handle}, 0u, 256u};
        const std::array<vk::WriteDescriptorSet, 3> ws{{
            {.dstSet = fallback_set2_, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ii},
            {.dstSet = fallback_set2_, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &si},
            {.dstSet = fallback_set2_, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi},
        }};
        dev.updateDescriptorSets(ws, {});
    }
    return true;
}

bool VkPathTracerPass::EnsureInitialized() {
    if (initialized_) {
        return true;
    }
    if (!hw_supported_ || init_failed_) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();

    // 1. Samplers
    auto [sr0, sp] = dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = 0.0f,
    });
    auto [sr1, sl] = dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = 0.0f,
    });
    if (sr0 != vk::Result::eSuccess || sr1 != vk::Result::eSuccess) {
        init_failed_ = true;
        return false;
    }
    samp_point_ = std::move(sp);
    samp_linear_ = std::move(sl);

    if (!EnsureFallbackResources()) {
        init_failed_ = true;
        return false;
    }

    // 2. Descriptor Set Layouts
    auto make_dsl = [&](const vk::DescriptorSetLayoutBinding* b, u32 n) {
        auto [r, l] = dev.createDescriptorSetLayoutUnique({.bindingCount = n, .pBindings = b});
        return (r == vk::Result::eSuccess) ? std::move(l) : vk::UniqueDescriptorSetLayout{};
    };
    const auto cs = vk::ShaderStageFlagBits::eCompute;
    const auto fs = vk::ShaderStageFlagBits::eFragment;

    // Diffuse Trace Set 0 (19 bindings: 0..18)
    const std::array<vk::DescriptorSetLayoutBinding, 19> b_tr{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, cs},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {3u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampledImage, 1u, cs},
        {6u, vk::DescriptorType::eSampledImage, 1u, cs},
        {7u, vk::DescriptorType::eSampledImage, 1u, cs},
        {8u, vk::DescriptorType::eSampledImage, 1u, cs},
        {9u, vk::DescriptorType::eSampler, 1u, cs},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {12u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {13u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {14u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {15u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {16u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {17u, vk::DescriptorType::eStorageImage, 1u, cs},
        {18u, vk::DescriptorType::eStorageBuffer, 1u, cs},
    }};
    trace_set0_dsl_ = make_dsl(b_tr.data(), static_cast<u32>(b_tr.size()));

    // Specular Trace Set 0 (18 bindings: 0..17; read-only HashGrid + full-res HDR screen reuse!)
    const std::array<vk::DescriptorSetLayoutBinding, 18> b_sp{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, cs},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {3u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampledImage, 1u, cs},
        {6u, vk::DescriptorType::eSampledImage, 1u, cs},
        {7u, vk::DescriptorType::eSampledImage, 1u, cs},
        {8u, vk::DescriptorType::eSampler, 1u, cs},
        {9u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {12u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {13u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {14u, vk::DescriptorType::eStorageImage, 1u, cs},
        {15u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {16u, vk::DescriptorType::eSampledImage, 1u, cs},
        {17u, vk::DescriptorType::eSampler, 1u, cs},
    }};
    spec_trace_set0_dsl_ = make_dsl(b_sp.data(), static_cast<u32>(b_sp.size()));

    // ReSTIR GI Temporal Set 0 (7 bindings: 0..6, binding 6 = per-vertex RG32UI Character Motion)
    const std::array<vk::DescriptorSetLayoutBinding, 7> b_rt{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eSampledImage, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampler, 1u, cs},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {5u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {6u, vk::DescriptorType::eSampledImage, 1u, cs},
    }};
    restir_temp_set0_dsl_ = make_dsl(b_rt.data(), static_cast<u32>(b_rt.size()));

    // ReSTIR GI Spatial Set 0 (8 bindings: 0..7)
    const std::array<vk::DescriptorSetLayoutBinding, 8> b_rs{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, cs},
        {1u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampler, 1u, cs},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {5u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {6u, vk::DescriptorType::eStorageImage, 1u, cs},
        {7u, vk::DescriptorType::eStorageBuffer, 1u, cs},
    }};
    restir_spat_set0_dsl_ = make_dsl(b_rs.data(), static_cast<u32>(b_rs.size()));

    // Denoise Temporal Set 0 (12 bindings: 0..11, binding 11 = per-vertex RG32UI Character Motion)
    const std::array<vk::DescriptorSetLayoutBinding, 12> b_dt{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eSampledImage, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampledImage, 1u, cs},
        {6u, vk::DescriptorType::eSampledImage, 1u, cs},
        {7u, vk::DescriptorType::eSampler, 1u, cs},
        {8u, vk::DescriptorType::eSampler, 1u, cs},
        {9u, vk::DescriptorType::eStorageImage, 1u, cs},
        {10u, vk::DescriptorType::eStorageImage, 1u, cs},
        {11u, vk::DescriptorType::eSampledImage, 1u, cs},
    }};
    denoise_temp_set0_dsl_ = make_dsl(b_dt.data(), static_cast<u32>(b_dt.size()));

    // Denoise A-Trous Set 0 (7 bindings: 0..6)
    const std::array<vk::DescriptorSetLayoutBinding, 7> b_at{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eSampledImage, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampler, 1u, cs},
        {5u, vk::DescriptorType::eStorageImage, 1u, cs},
        {6u, vk::DescriptorType::eStorageImage, 1u, cs},
    }};
    atrous_set0_dsl_ = make_dsl(b_at.data(), static_cast<u32>(b_at.size()));

    // Composite Set 0 (10 bindings: 0..9)
    const std::array<vk::DescriptorSetLayoutBinding, 10> b_cp{{
        {0u, vk::DescriptorType::eSampledImage, 1u, fs},
        {1u, vk::DescriptorType::eSampledImage, 1u, fs},
        {2u, vk::DescriptorType::eSampledImage, 1u, fs},
        {3u, vk::DescriptorType::eSampledImage, 1u, fs},
        {4u, vk::DescriptorType::eSampledImage, 1u, fs},
        {5u, vk::DescriptorType::eSampledImage, 1u, fs},
        {6u, vk::DescriptorType::eSampledImage, 1u, fs},
        {7u, vk::DescriptorType::eSampledImage, 1u, fs},
        {8u, vk::DescriptorType::eSampler, 1u, fs},
        {9u, vk::DescriptorType::eSampler, 1u, fs},
    }};
    comp_set0_dsl_ = make_dsl(b_cp.data(), static_cast<u32>(b_cp.size()));
    empty_set1_dsl_ = make_dsl(nullptr, 0u);

    if (!trace_set0_dsl_ || !spec_trace_set0_dsl_ || !restir_temp_set0_dsl_ ||
        !restir_spat_set0_dsl_ || !denoise_temp_set0_dsl_ || !atrous_set0_dsl_ ||
        !comp_set0_dsl_ || !empty_set1_dsl_) {
        init_failed_ = true;
        return false;
    }

    // 3. Descriptor Pool & Ring Descriptor Sets
    const u32 max_sets = kFramesInFlight * 10u + 2u;
    const std::array<vk::DescriptorPoolSize, 6> psizes{{
        {vk::DescriptorType::eAccelerationStructureKHR, kFramesInFlight * 3u},
        {vk::DescriptorType::eUniformBuffer, kFramesInFlight * 8u},
        {vk::DescriptorType::eStorageBuffer, kFramesInFlight * 26u},
        {vk::DescriptorType::eSampledImage, kFramesInFlight * 54u},
        {vk::DescriptorType::eStorageImage, kFramesInFlight * 12u},
        {vk::DescriptorType::eSampler, kFramesInFlight * 18u},
    }};
    auto [pr, pool] = dev.createDescriptorPoolUnique({
        .maxSets = max_sets,
        .poolSizeCount = static_cast<u32>(psizes.size()),
        .pPoolSizes = psizes.data(),
    });
    if (pr != vk::Result::eSuccess) {
        init_failed_ = true;
        return false;
    }
    desc_pool_ = std::move(pool);

    auto alloc_set = [&](vk::DescriptorSetLayout l) -> vk::DescriptorSet {
        auto [ar, s] = dev.allocateDescriptorSets({
            .descriptorPool = *desc_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &l,
        });
        return (ar == vk::Result::eSuccess && !s.empty()) ? s[0] : vk::DescriptorSet{};
    };
    empty_set1_ = alloc_set(*empty_set1_dsl_);
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        auto& sl_ref = ring_[i];
        sl_ref.trace_set0 = alloc_set(*trace_set0_dsl_);
        sl_ref.spec_trace_set0 = alloc_set(*spec_trace_set0_dsl_);
        sl_ref.restir_temp_set0 = alloc_set(*restir_temp_set0_dsl_);
        sl_ref.restir_spat_set0 = alloc_set(*restir_spat_set0_dsl_);
        sl_ref.denoise_temp_set0 = alloc_set(*denoise_temp_set0_dsl_);
        for (u32 a = 0u; a < 3u; ++a) {
            sl_ref.atrous_set0[a] = alloc_set(*atrous_set0_dsl_);
        }
        sl_ref.comp_set0 = alloc_set(*comp_set0_dsl_);
        sl_ref.debug_set0 = alloc_set(*comp_set0_dsl_);
    }

    if (!EnsurePipelines()) {
        init_failed_ = true;
        return false;
    }

    initialized_ = true;
    return true;
}

bool VkPathTracerPass::EnsurePipelines() {
    if (pipes_ready_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    const vk::PipelineCache pcache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : VK_NULL_HANDLE;

    // Trace layout: Set 0 -> Set 1 (empty) -> Set 2 (Bindless or fallback)
    const vk::DescriptorSetLayout set2_l =
        (bindless_ && bindless_->IsAvailable()) ? bindless_->SetLayout() : *fallback_set2_dsl_;
    const std::array<vk::DescriptorSetLayout, 3> tr_dsls{*trace_set0_dsl_, *empty_set1_dsl_, set2_l};
    const std::array<vk::DescriptorSetLayout, 3> sp_dsls{*spec_trace_set0_dsl_, *empty_set1_dsl_, set2_l};
    auto make_pl = [&](const vk::DescriptorSetLayout* dsls, u32 nd,
                       const vk::PushConstantRange* pc = nullptr) {
        auto [r, pl] = dev.createPipelineLayoutUnique({
            .setLayoutCount = nd,
            .pSetLayouts = dsls,
            .pushConstantRangeCount = pc ? 1u : 0u,
            .pPushConstantRanges = pc,
        });
        return (r == vk::Result::eSuccess) ? std::move(pl) : vk::UniquePipelineLayout{};
    };

    const vk::DescriptorSetLayout rt_l = *restir_temp_set0_dsl_;
    const vk::DescriptorSetLayout rs_l = *restir_spat_set0_dsl_;
    const vk::DescriptorSetLayout dt_l = *denoise_temp_set0_dsl_;
    const vk::DescriptorSetLayout at_l = *atrous_set0_dsl_;
    const vk::DescriptorSetLayout cp_l = *comp_set0_dsl_;
    const vk::PushConstantRange at_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                       sizeof(RtPathTracerAtrousPush)};
    const vk::PushConstantRange cp_pcr{vk::ShaderStageFlagBits::eFragment, 0u,
                                       sizeof(RtPathTracerCompPush)};

    trace_pipe_layout_ = make_pl(tr_dsls.data(), 3u);
    spec_trace_pipe_layout_ = make_pl(sp_dsls.data(), 3u);
    restir_temp_pipe_layout_ = make_pl(&rt_l, 1u);
    restir_spat_pipe_layout_ = make_pl(&rs_l, 1u);
    denoise_temp_pipe_layout_ = make_pl(&dt_l, 1u);
    atrous_pipe_layout_ = make_pl(&at_l, 1u, &at_pcr);
    comp_pipe_layout_ = make_pl(&cp_l, 1u, &cp_pcr);
    if (!trace_pipe_layout_ || !spec_trace_pipe_layout_ || !restir_temp_pipe_layout_ ||
        !restir_spat_pipe_layout_ || !denoise_temp_pipe_layout_ || !atrous_pipe_layout_ ||
        !comp_pipe_layout_) {
        return false;
    }

    // Specialize rayQueryEXT compute pipelines on `constant_id = 7` (`kRtOmmActive`).
    const u32 omm_active_val = instance_.IsOpacityMicromapSupported() ? 1u : 0u;
    const vk::SpecializationMapEntry omm_entry{7u, 0u, sizeof(u32)};
    const vk::SpecializationInfo omm_spec{1u, &omm_entry, sizeof(u32), &omm_active_val};

    auto make_cp = [&](const u32* words, size_t bytes, vk::PipelineLayout pl, bool use_omm) {
        auto mod = CreateShaderMod(dev, words, bytes);
        if (!mod) {
            return vk::UniquePipeline{};
        }
        auto [r, p] = dev.createComputePipelineUnique(
            pcache,
            vk::ComputePipelineCreateInfo{
                .stage = {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = *mod,
                    .pName = "main",
                    .pSpecializationInfo = use_omm ? &omm_spec : nullptr,
                },
                .layout = pl,
            });
        return (r == vk::Result::eSuccess) ? std::move(p) : vk::UniquePipeline{};
    };

    const bool use_omm2 = instance_.IsOpacityMicromapSupported();
    trace_pipe_ = make_cp(use_omm2 ? RT_PT_TRACE_OMM2_COMP : RT_PT_TRACE_COMP,
                          use_omm2 ? sizeof(RT_PT_TRACE_OMM2_COMP) : sizeof(RT_PT_TRACE_COMP),
                          *trace_pipe_layout_, true);
    spec_trace_pipe_ =
        make_cp(use_omm2 ? RT_PT_TRACE_SPEC_OMM2_COMP : RT_PT_TRACE_SPEC_COMP,
                use_omm2 ? sizeof(RT_PT_TRACE_SPEC_OMM2_COMP) : sizeof(RT_PT_TRACE_SPEC_COMP),
                *spec_trace_pipe_layout_, true);
    restir_temp_pipe_ = make_cp(RT_PT_RESTIR_GI_TEMPORAL_COMP, sizeof(RT_PT_RESTIR_GI_TEMPORAL_COMP),
                                *restir_temp_pipe_layout_, false);
    restir_spat_pipe_ = make_cp(RT_PT_RESTIR_GI_SPATIAL_COMP, sizeof(RT_PT_RESTIR_GI_SPATIAL_COMP),
                                *restir_spat_pipe_layout_, true);
    denoise_temp_pipe_ = make_cp(RT_PT_DENOISE_TEMPORAL_COMP, sizeof(RT_PT_DENOISE_TEMPORAL_COMP),
                                 *denoise_temp_pipe_layout_, false);
    atrous_pipe_ = make_cp(RT_PT_DENOISE_ATROUS_COMP, sizeof(RT_PT_DENOISE_ATROUS_COMP),
                           *atrous_pipe_layout_, false);

    comp_vs_ = CreateShaderMod(dev, FULLSCREEN_VERT, sizeof(FULLSCREEN_VERT));
    comp_fs_ = CreateShaderMod(dev, RT_PT_COMPOSITE_FRAG, sizeof(RT_PT_COMPOSITE_FRAG));

    if (!trace_pipe_ || !spec_trace_pipe_ || !restir_temp_pipe_ || !restir_spat_pipe_ ||
        !denoise_temp_pipe_ || !atrous_pipe_ || !comp_vs_ || !comp_fs_) {
        return false;
    }

    pipes_ready_ = true;
    return true;
}

vk::Pipeline VkPathTracerPass::GetOrCreateCompositePipeline(vk::Format color_format,
                                                            bool opaque_debug) {
    const CompPipeKey key{color_format, opaque_debug};
    if (auto it = comp_pipes_.find(key); it != comp_pipes_.end()) {
        return *it->second;
    }
    const vk::Device dev = instance_.GetDevice();
    const vk::PipelineCache pcache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : VK_NULL_HANDLE;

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
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState cba{
        .blendEnable = opaque_debug ? VK_FALSE : VK_TRUE,
        .srcColorBlendFactor = vk::BlendFactor::eOne,
        .dstColorBlendFactor = opaque_debug ? vk::BlendFactor::eZero : vk::BlendFactor::eOne,
        .colorBlendOp = vk::BlendOp::eAdd,
        .srcAlphaBlendFactor = vk::BlendFactor::eZero,
        .dstAlphaBlendFactor = vk::BlendFactor::eOne,
        .alphaBlendOp = vk::BlendOp::eAdd,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB |
                          (opaque_debug ? vk::ColorComponentFlagBits::eA
                                        : vk::ColorComponentFlags{}),
    };
    const vk::PipelineColorBlendStateCreateInfo cb{.attachmentCount = 1u, .pAttachments = &cba};
    const std::array<vk::DynamicState, 2> dyn_s{vk::DynamicState::eViewport,
                                                vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo ds{
        .dynamicStateCount = static_cast<u32>(dyn_s.size()),
        .pDynamicStates = dyn_s.data(),
    };
    const vk::PipelineRenderingCreateInfo rci{
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_format,
    };
    auto [res, pipe] = dev.createGraphicsPipelineUnique(
        pcache,
        vk::GraphicsPipelineCreateInfo{
            .pNext = &rci,
            .stageCount = static_cast<u32>(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pColorBlendState = &cb,
            .pDynamicState = &ds,
            .layout = *comp_pipe_layout_,
        });
    if (res != vk::Result::eSuccess) {
        return {};
    }
    const vk::Pipeline h = *pipe;
    comp_pipes_.emplace(key, std::move(pipe));
    return h;
}

bool VkPathTracerPass::EnsureTargets(u32 full_w, u32 full_h) {
    const u32 hw = ComputeRtPtHalfDim(full_w);
    const u32 hh = ComputeRtPtHalfDim(full_h);
    if (full_w_ == full_w && full_h_ == full_h && gi_res_work_.handle && raw_diff_.view &&
        diff_ping_.view && ring_[0].ubo.handle) {
        return true;
    }

    ReleaseDisabledTargets(/*wait_idle=*/false);

    const u64 res_bytes = static_cast<u64>(hw) * static_cast<u64>(hh) * sizeof(GpuRestirGiReservoir);
    gi_res_work_ = CreateOwnedBuffer(res_bytes,
                                     vk::BufferUsageFlagBits::eStorageBuffer |
                                         vk::BufferUsageFlagBits::eTransferDst,
                                     "RTPT:GiResWork", false);
    gi_res_hist_ = CreateOwnedBuffer(res_bytes,
                                     vk::BufferUsageFlagBits::eStorageBuffer |
                                         vk::BufferUsageFlagBits::eTransferDst,
                                     "RTPT:GiResHist", false);
    raw_diff_ = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RTPT:RawDiff");
    raw_spec_ = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RTPT:RawSpec");
    diff_ping_ = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RTPT:DiffPing");
    spec_ping_ = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat, "RTPT:SpecPing");
    for (u32 i = 0u; i < 2u; ++i) {
        diff_hist_[i] = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat,
                                         i == 0u ? "RTPT:DiffHist0" : "RTPT:DiffHist1");
        spec_hist_[i] = CreateOwnedImage(hw, hh, vk::Format::eR16G16B16A16Sfloat,
                                         i == 0u ? "RTPT:SpecHist0" : "RTPT:SpecHist1");
        gbuf_hist_[i] = CreateOwnedImage(hw, hh, vk::Format::eR32G32Uint,
                                         i == 0u ? "RTPT:GbufHist0" : "RTPT:GbufHist1");
    }

    const vk::Device dev = instance_.GetDevice();
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        auto& sl = ring_[i];
        sl.ubo = CreateOwnedBuffer(sizeof(RtPathTracerUbo), vk::BufferUsageFlagBits::eUniformBuffer,
                                   "RTPT:Ubo", true);
        sl.stats_buf = CreateOwnedBuffer(512u,
                                         vk::BufferUsageFlagBits::eStorageBuffer |
                                             vk::BufferUsageFlagBits::eTransferDst,
                                         "RTPT:Stats", true);
        if (timestamp_period_ns_ > 0.0) {
            auto [qr, qp] = dev.createQueryPoolUnique({
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = kQueriesPerFrame,
            });
            if (qr == vk::Result::eSuccess) {
                sl.timing_pool = std::move(qp);
            }
        }
    }

    if (!gi_res_work_.handle || !gi_res_hist_.handle || !raw_diff_.view || !raw_spec_.view ||
        !diff_ping_.view || !spec_ping_.view || !diff_hist_[0].view || !diff_hist_[1].view ||
        !spec_hist_[0].view || !spec_hist_[1].view || !gbuf_hist_[0].view || !gbuf_hist_[1].view ||
        !ring_[0].ubo.handle || !ring_[0].stats_buf.handle) {
        ReleaseDisabledTargets(/*wait_idle=*/false);
        return false;
    }

    full_w_ = full_w;
    full_h_ = full_h;
    half_w_ = hw;
    half_h_ = hh;
    targets_primed_ = false;
    has_prev_cam_ = false;
    return true;
}

bool VkPathTracerPass::Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtPathTracerFrameInputs& in, int mode, vk::Image proxy_img,
                               u32 proxy_w, u32 proxy_h) {
    if (mode <= 0 || !hw_supported_ || !hdr_view || !in.depth_view || !in.normal_view ||
        !in.mat_view || !in.g0_view || !in.g2_view || !in.cam.valid) {
        return false;
    }

    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w > 0u && proxy_h > 0u);
    const u32 w = use_proxy ? proxy_w : hdr_image.info.size.width;
    const u32 h = use_proxy ? proxy_h : hdr_image.info.size.height;
    if (w < 8u || h < 8u) {
        return false;
    }

    if (!EnsureInitialized() || !EnsureTargets(w, h)) {
        return false;
    }
    if (!rt_accel_.BuildFrame(in.cam)) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    const vk::Buffer inst_buf = rt_accel_.ActiveInstancesBuffer();
    if (!tlas || !meta_buf || !inst_buf) {
        return false;
    }

    const vk::Pipeline comp_pipe =
        GetOrCreateCompositePipeline(hdr_image.info.pixel_format, /*opaque_debug=*/false);
    if (!comp_pipe) {
        return false;
    }

    const u32 slot_idx = ring_cursor_++ % kFramesInFlight;
    active_ring_slot_ = slot_idx;
    auto& slot = ring_[slot_idx];
    if (slot.last_used_tick != 0u && !scheduler_.IsFree(slot.last_used_tick)) {
        scheduler_.Wait(slot.last_used_tick);
        PollCompletedTimings();
    }

    ++frame_idx_;
    hist_slot_ ^= 1u;
    const u32 cur_h = hist_slot_ & 1u;
    const u32 prev_h = cur_h ^ 1u;

    // Detect camera teleport (> 12 m) to reset temporal history cleanly
    bool hist_valid = has_prev_cam_ && targets_primed_;
    if (hist_valid) {
        const float dx = in.cam.inv_view[3] - prev_cam_.inv_view[3];
        const float dy = in.cam.inv_view[7] - prev_cam_.inv_view[7];
        const float dz = in.cam.inv_view[11] - prev_cam_.inv_view[11];
        if (dx * dx + dy * dy + dz * dz > 144.0f) {
            hist_valid = false;
        }
    }

    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    const bool has_hg = (rt_hash_grid_ != nullptr && rt_hash_grid_->ExecutedThisFrame() &&
                         rt_hash_grid_->ActiveKeysBuffer() && rt_hash_grid_->ActiveAccumBuffer() &&
                         rt_hash_grid_->ActiveResolvedBuffer());
    const vk::Buffer lights_buf =
        (in.clustered_lights && in.clustered_lights->ActiveLightsBuffer())
            ? in.clustered_lights->ActiveLightsBuffer()
            : vk::Buffer{dummy_ssbo_.handle};
    const u32 light_count =
        (in.clustered_lights && in.clustered_lights->ActiveLightsBuffer())
            ? in.clustered_lights->ActiveLightCount()
            : 0u;

    u32 flags = 0u;
    if (has_bindless) flags |= kRtPtFlagHasBindless;
    if (in.dir_valid && in.dir_ssbo_info.buffer) flags |= kRtPtFlagHasDirLight;
    if (in.fog_valid && in.fog_ssbo_info.buffer) flags |= kRtPtFlagHasFogCb;
    if (light_count > 0u) flags |= kRtPtFlagHasClusterLights;
    if (has_hg) {
        flags |= kRtPtFlagHasHashGridRead;
        if (mode >= 2) {
            flags |= kRtPtFlagHasHashGridWrite; // 360-deg off-screen cache feedback on Med/High!
        }
    }
    if (hist_valid) flags |= kRtPtFlagHistValid;
    const int sh2_override = BbSettings::EffectiveRtPtSh2Mode();
    const bool enable_sh2 = (sh2_override == 2) || (sh2_override == 0 && mode >= 2);
    if (enable_sh2) flags |= kRtPtFlagMoonShadowBounce;
    if (mode >= 3) flags |= kRtPtFlagTwoCandDiffRis;
    if (mode == 1) flags |= kRtPtFlagCheckerSpec | kRtPtFlagCutoutOpaque;
    const bool has_obj_mv = bool(in.obj_motion_view);
    if (has_obj_mv) flags |= kRtPtFlagHasObjMotion;
    if (in.debug_mode == 5) flags |= kRtPtFlagDebugSourceTag;
    const vk::Image hdr_vk_img = use_proxy ? proxy_img : hdr_image.GetImage();
    const bool has_full_hdr = bool(hdr_vk_img) && bool(hdr_view);
    if (has_full_hdr) flags |= kRtPtFlagHasFullHdr;

    RtPathTracerUbo ubo{};
    std::memcpy(ubo.cur_inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(ubo.cur_inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(ubo.cur_inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(ubo.cur_view_row0, &in.cam.view[0], 16u);
    std::memcpy(ubo.cur_view_row1, &in.cam.view[4], 16u);
    std::memcpy(ubo.cur_view_row2, &in.cam.view[8], 16u);
    std::memcpy(ubo.cur_proj, in.cam.proj.data(), 16u);
    const auto& pcam = hist_valid ? prev_cam_ : in.cam;
    std::memcpy(ubo.prev_view_row0, &pcam.view[0], 16u);
    std::memcpy(ubo.prev_view_row1, &pcam.view[4], 16u);
    std::memcpy(ubo.prev_view_row2, &pcam.view[8], 16u);
    std::memcpy(ubo.prev_proj, pcam.proj.data(), 16u);
    ubo.jitter_inv_half[0] = in.cam.jitter[0] / float(w);
    ubo.jitter_inv_half[1] = in.cam.jitter[1] / float(h);
    ubo.jitter_inv_half[2] = 1.0f / float(half_w_);
    ubo.jitter_inv_half[3] = 1.0f / float(half_h_);
    ubo.prev_jitter_inv_full[0] = pcam.jitter[0] / float(w);
    ubo.prev_jitter_inv_full[1] = pcam.jitter[1] / float(h);
    ubo.prev_jitter_inv_full[2] = 1.0f / float(w);
    ubo.prev_jitter_inv_full[3] = 1.0f / float(h);
    ubo.dims[0] = half_w_;
    ubo.dims[1] = half_h_;
    ubo.dims[2] = w;
    ubo.dims[3] = h;
    ubo.params0[0] = flags;
    ubo.params0[1] = frame_idx_;
    ubo.params0[2] = light_count;
    ubo.params0[3] = in.dir_d0_dword_offset;
    ubo.params1[0] = in.fog_d0_dword_offset;
    ubo.params1[1] = (mode >= 3) ? 128u : ((mode == 2) ? 96u : 64u);
    ubo.params1[2] = kRtHashGridCapacityMask;
    ubo.params1[3] = (mode >= 2) ? 4u : 3u;
    const float spec_gloss_min = BbSettings::EffectiveRtPtSpecGlossMin(mode);
    const float sky_scale = BbSettings::EffectiveRtPtSkyScale();
    const float mb_gain = BbSettings::EffectiveRtPtMultiBounceGain(mode);
    const float dark_floor = BbSettings::EffectiveRtPtDarkFloor();
    const float spec_intensity = BbSettings::EffectiveRtPtSpecIntensity();
    ubo.tunings0[0] = (mode >= 3) ? 128.0f : ((mode == 2) ? 96.0f : 64.0f); // max_ray_dist_m
    ubo.tunings0[1] = spec_gloss_min;                                       // spec_gloss_min
    ubo.tunings0[2] = sky_scale;                                            // calibrated Gothic sky
    ubo.tunings0[3] = mb_gain;                                              // multi_bounce_gain
    ubo.tunings1[0] = BbSettings::EffectiveRtPtFireflyDiff();               // firefly_diff
    ubo.tunings1[1] = BbSettings::EffectiveRtPtFireflySpec();               // firefly_spec
    ubo.tunings1[2] = (mode >= 3) ? 12.0f : 10.0f;                          // temporal_m_max
    ubo.tunings1[3] = (mode >= 3) ? 14.0f : 12.0f;                          // spatial_radius_px
    ubo.tunings2[0] = (mode >= 3) ? 8.0f : ((mode == 2) ? 6.0f : 4.0f);     // cutout_max_dist_m
    ubo.tunings2[1] = in.bounce_intensity;
    ubo.tunings2[2] = dark_floor;                                           // dark_floor
    ubo.step_ctrl[1] = static_cast<u32>(in.debug_mode);
    ubo.step_ctrl[2] = static_cast<u32>(mode);

    std::memcpy(slot.ubo.mapped, &ubo, sizeof(ubo));
    if (!slot.ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.ubo.alloc, 0u, sizeof(ubo));
    }

    // Update Descriptor Sets for all 6 passes
    const vk::Device dev = instance_.GetDevice();
    const vk::WriteDescriptorSetAccelerationStructureKHR tlas_as{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo inst_bi{inst_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo ubo_bi{vk::Buffer{slot.ubo.handle}, 0u, sizeof(RtPathTracerUbo)};
    const vk::DescriptorBufferInfo lights_bi{lights_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo dir_bi =
        (in.dir_valid && in.dir_ssbo_info.buffer)
            ? in.dir_ssbo_info
            : vk::DescriptorBufferInfo{vk::Buffer{dummy_ssbo_.handle}, 0u, 256u};
    const vk::DescriptorBufferInfo fog_bi =
        (in.fog_valid && in.fog_ssbo_info.buffer)
            ? in.fog_ssbo_info
            : vk::DescriptorBufferInfo{vk::Buffer{dummy_ssbo_.handle}, 0u, 256u};
    const vk::DescriptorBufferInfo hg_keys_bi{
        has_hg ? rt_hash_grid_->ActiveKeysBuffer() : vk::Buffer{dummy_ssbo_.handle}, 0u,
        VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo hg_acc_bi{
        has_hg ? rt_hash_grid_->ActiveAccumBuffer() : vk::Buffer{dummy_ssbo_.handle}, 0u,
        VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo hg_res_bi{
        has_hg ? rt_hash_grid_->ActiveResolvedBuffer() : vk::Buffer{dummy_ssbo_.handle}, 0u,
        VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo res_w_bi{vk::Buffer{gi_res_work_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo res_h_bi{vk::Buffer{gi_res_hist_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u,
                                         sizeof(RtPathTracerGpuCounters)};
    const vk::DescriptorBufferInfo st_spec_bi{vk::Buffer{slot.stats_buf.handle}, 256u, 32u};

    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo mat_ii{VK_NULL_HANDLE, in.mat_view, in.mat_layout};
    const vk::DescriptorImageInfo g0_ii{VK_NULL_HANDLE, in.g0_view, in.g0_layout};
    const vk::DescriptorImageInfo g2_ii{VK_NULL_HANDLE, in.g2_view, in.g2_layout};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const vk::DescriptorImageInfo rdiff_g{VK_NULL_HANDLE, *raw_diff_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo rdiff_r{VK_NULL_HANDLE, *raw_diff_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rspec_g{VK_NULL_HANDLE, *raw_spec_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo rspec_r{VK_NULL_HANDLE, *raw_spec_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dping_g{VK_NULL_HANDLE, *diff_ping_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dping_r{VK_NULL_HANDLE, *diff_ping_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sping_g{VK_NULL_HANDLE, *spec_ping_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sping_r{VK_NULL_HANDLE, *spec_ping_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dh_cg{VK_NULL_HANDLE, *diff_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dh_cr{VK_NULL_HANDLE, *diff_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dh_pr{VK_NULL_HANDLE, *diff_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sh_cg{VK_NULL_HANDLE, *spec_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sh_cr{VK_NULL_HANDLE, *spec_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sh_pr{VK_NULL_HANDLE, *spec_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo obj_mv_ii{
        VK_NULL_HANDLE, has_obj_mv ? in.obj_motion_view : *gbuf_hist_[cur_h].view,
        has_obj_mv ? in.obj_motion_layout : vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo full_hdr_ii{
        VK_NULL_HANDLE, has_full_hdr ? hdr_view : *dummy_rgba_img_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};

    std::array<vk::WriteDescriptorSet, 106> ws{};
    u32 wn = 0u;
    auto push_as = [&](vk::DescriptorSet ds, u32 b) {
        ws[wn++] = {.pNext = &tlas_as, .dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
    };
    auto push_buf = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType dt, const vk::DescriptorBufferInfo* bi) {
        ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = dt, .pBufferInfo = bi};
    };
    auto push_img = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType dt, const vk::DescriptorImageInfo* ii) {
        ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = dt, .pImageInfo = ii};
    };

    // Pass 1A: Diffuse Trace (19)
    push_as(slot.trace_set0, 0u);
    push_buf(slot.trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    push_buf(slot.trace_set0, 2u, vk::DescriptorType::eStorageBuffer, &inst_bi);
    push_buf(slot.trace_set0, 3u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    push_img(slot.trace_set0, 4u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.trace_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_img(slot.trace_set0, 6u, vk::DescriptorType::eSampledImage, &mat_ii);
    push_img(slot.trace_set0, 7u, vk::DescriptorType::eSampledImage, &g0_ii);
    push_img(slot.trace_set0, 8u, vk::DescriptorType::eSampledImage, &g2_ii);
    push_img(slot.trace_set0, 9u, vk::DescriptorType::eSampler, &sp_ii);
    push_buf(slot.trace_set0, 10u, vk::DescriptorType::eStorageBuffer, &lights_bi);
    push_buf(slot.trace_set0, 11u, vk::DescriptorType::eStorageBuffer, &dir_bi);
    push_buf(slot.trace_set0, 12u, vk::DescriptorType::eStorageBuffer, &fog_bi);
    push_buf(slot.trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &hg_keys_bi);
    push_buf(slot.trace_set0, 14u, vk::DescriptorType::eStorageBuffer, &hg_acc_bi);
    push_buf(slot.trace_set0, 15u, vk::DescriptorType::eStorageBuffer, &hg_res_bi);
    push_buf(slot.trace_set0, 16u, vk::DescriptorType::eStorageBuffer, &res_w_bi);
    push_img(slot.trace_set0, 17u, vk::DescriptorType::eStorageImage, &gb_cg);
    push_buf(slot.trace_set0, 18u, vk::DescriptorType::eStorageBuffer, &st_bi);

    // Pass 1A: Specular Trace (16; read-only HashGrid keys+resolved)
    push_as(slot.spec_trace_set0, 0u);
    push_buf(slot.spec_trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    push_buf(slot.spec_trace_set0, 2u, vk::DescriptorType::eStorageBuffer, &inst_bi);
    push_buf(slot.spec_trace_set0, 3u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    push_img(slot.spec_trace_set0, 4u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.spec_trace_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_img(slot.spec_trace_set0, 6u, vk::DescriptorType::eSampledImage, &mat_ii);
    push_img(slot.spec_trace_set0, 7u, vk::DescriptorType::eSampledImage, &g0_ii);
    push_img(slot.spec_trace_set0, 8u, vk::DescriptorType::eSampler, &sp_ii);
    push_buf(slot.spec_trace_set0, 9u, vk::DescriptorType::eStorageBuffer, &lights_bi);
    push_buf(slot.spec_trace_set0, 10u, vk::DescriptorType::eStorageBuffer, &dir_bi);
    push_buf(slot.spec_trace_set0, 11u, vk::DescriptorType::eStorageBuffer, &fog_bi);
    push_buf(slot.spec_trace_set0, 12u, vk::DescriptorType::eStorageBuffer, &hg_keys_bi);
    push_buf(slot.spec_trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &hg_res_bi);
    push_img(slot.spec_trace_set0, 14u, vk::DescriptorType::eStorageImage, &rspec_g);
    push_buf(slot.spec_trace_set0, 15u, vk::DescriptorType::eStorageBuffer, &st_spec_bi);
    push_img(slot.spec_trace_set0, 16u, vk::DescriptorType::eSampledImage, &full_hdr_ii);
    push_img(slot.spec_trace_set0, 17u, vk::DescriptorType::eSampler, &sl_ii);

    // Pass 2: ReSTIR GI Temporal (7)
    push_buf(slot.restir_temp_set0, 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    push_img(slot.restir_temp_set0, 1u, vk::DescriptorType::eSampledImage, &gb_cr);
    push_img(slot.restir_temp_set0, 2u, vk::DescriptorType::eSampledImage, &gb_pr);
    push_img(slot.restir_temp_set0, 3u, vk::DescriptorType::eSampler, &sp_ii);
    push_buf(slot.restir_temp_set0, 4u, vk::DescriptorType::eStorageBuffer, &res_w_bi);
    push_buf(slot.restir_temp_set0, 5u, vk::DescriptorType::eStorageBuffer, &res_h_bi);
    push_img(slot.restir_temp_set0, 6u, vk::DescriptorType::eSampledImage, &obj_mv_ii);

    // Pass 3: ReSTIR GI Spatial (8)
    push_as(slot.restir_spat_set0, 0u);
    push_buf(slot.restir_spat_set0, 1u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    push_img(slot.restir_spat_set0, 2u, vk::DescriptorType::eSampledImage, &gb_cr);
    push_img(slot.restir_spat_set0, 3u, vk::DescriptorType::eSampler, &sp_ii);
    push_buf(slot.restir_spat_set0, 4u, vk::DescriptorType::eStorageBuffer, &res_w_bi);
    push_buf(slot.restir_spat_set0, 5u, vk::DescriptorType::eStorageBuffer, &res_h_bi);
    push_img(slot.restir_spat_set0, 6u, vk::DescriptorType::eStorageImage, &rdiff_g);
    push_buf(slot.restir_spat_set0, 7u, vk::DescriptorType::eStorageBuffer, &st_bi);

    // Pass 4: Denoise Temporal (12)
    push_buf(slot.denoise_temp_set0, 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
    push_img(slot.denoise_temp_set0, 1u, vk::DescriptorType::eSampledImage, &rdiff_r);
    push_img(slot.denoise_temp_set0, 2u, vk::DescriptorType::eSampledImage, &rspec_r);
    push_img(slot.denoise_temp_set0, 3u, vk::DescriptorType::eSampledImage, &dh_pr);
    push_img(slot.denoise_temp_set0, 4u, vk::DescriptorType::eSampledImage, &sh_pr);
    push_img(slot.denoise_temp_set0, 5u, vk::DescriptorType::eSampledImage, &gb_cr);
    push_img(slot.denoise_temp_set0, 6u, vk::DescriptorType::eSampledImage, &gb_pr);
    push_img(slot.denoise_temp_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
    push_img(slot.denoise_temp_set0, 8u, vk::DescriptorType::eSampler, &sl_ii);
    push_img(slot.denoise_temp_set0, 9u, vk::DescriptorType::eStorageImage, &dh_cg);
    push_img(slot.denoise_temp_set0, 10u, vk::DescriptorType::eStorageImage, &sh_cg);
    push_img(slot.denoise_temp_set0, 11u, vk::DescriptorType::eSampledImage, &obj_mv_ii);

    // Pass 5: Denoise A-Trous x3 (0: hist->ping, 1: ping->raw, 2: raw->ping -> 21 writes)
    auto bind_at = [&](vk::DescriptorSet ds, const vk::DescriptorImageInfo* di,
                       const vk::DescriptorImageInfo* si, const vk::DescriptorImageInfo* do_i,
                       const vk::DescriptorImageInfo* so_i) {
        push_buf(ds, 0u, vk::DescriptorType::eUniformBuffer, &ubo_bi);
        push_img(ds, 1u, vk::DescriptorType::eSampledImage, di);
        push_img(ds, 2u, vk::DescriptorType::eSampledImage, si);
        push_img(ds, 3u, vk::DescriptorType::eSampledImage, &gb_cr);
        push_img(ds, 4u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(ds, 5u, vk::DescriptorType::eStorageImage, do_i);
        push_img(ds, 6u, vk::DescriptorType::eStorageImage, so_i);
    };
    bind_at(slot.atrous_set0[0], &dh_cr, &sh_cr, &dping_g, &sping_g);
    bind_at(slot.atrous_set0[1], &dping_r, &sping_r, &rdiff_g, &rspec_g);
    bind_at(slot.atrous_set0[2], &rdiff_r, &rspec_r, &dping_g, &sping_g);

    static const u32 rr_atrous_env = []() -> u32 {
        const char* env = std::getenv("BB_PT_RR_ATROUS");
        if (env && env[0] == '1') return 1u;
        if (env && env[0] == '0') return 0u;
        return 3u;
    }();
    const bool rr_light_atrous = BbStats::dlss_rr_active.load(std::memory_order_relaxed) &&
                                 in.debug_mode <= 1;
    const int atrous_ov = BbSettings::EffectiveRtPtAtrousOverride();
    const u32 num_atrous =
        (atrous_ov >= 0) ? static_cast<u32>(atrous_ov)
                         : ((mode == 1) ? 1u : (rr_light_atrous ? rr_atrous_env : 3u));
    last_atrous_passes_ = num_atrous;

    // Pass 6: Composite (10) — read temporal history directly when A-Trous is bypassed (0 passes).
    push_img(slot.comp_set0, 0u, vk::DescriptorType::eSampledImage,
             (num_atrous == 0u) ? &dh_cr : &dping_r);
    push_img(slot.comp_set0, 1u, vk::DescriptorType::eSampledImage,
             (num_atrous == 0u) ? &sh_cr : &sping_r);
    push_img(slot.comp_set0, 2u, vk::DescriptorType::eSampledImage, &gb_cr);
    push_img(slot.comp_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.comp_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_img(slot.comp_set0, 5u, vk::DescriptorType::eSampledImage, &mat_ii);
    push_img(slot.comp_set0, 6u, vk::DescriptorType::eSampledImage, &g0_ii);
    push_img(slot.comp_set0, 7u, vk::DescriptorType::eSampledImage, &g2_ii);
    push_img(slot.comp_set0, 8u, vk::DescriptorType::eSampler, &sp_ii);
    push_img(slot.comp_set0, 9u, vk::DescriptorType::eSampler, &sl_ii);

    dev.updateDescriptorSets(wn, ws.data(), 0u, nullptr);

    scheduler_.EndRendering();

    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_Ssgi);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x3E003E01ULL, w, h, static_cast<u32>(mode)), [w, h, mode] {
            return fmt::format("RT:PathTracing ({}) {}x{} [VK_KHR_ray_query]",
                               (mode >= 3) ? "High" : (mode == 2 ? "Medium" : "Low"), w, h);
        });
    }

    const vk::QueryPool qpool = slot.timing_pool ? *slot.timing_pool : vk::QueryPool{};
    const bool need_prime = !targets_primed_;
    targets_primed_ = true;

    const vk::Buffer st_h{slot.stats_buf.handle};
    const vk::Buffer res_w_h{gi_res_work_.handle};
    const vk::Buffer res_h_h{gi_res_hist_.handle};
    const vk::Buffer hg_keys_h{hg_keys_bi.buffer};
    const u64 res_h_sz = gi_res_hist_.size_bytes;

    const vk::Image rdiff_img = raw_diff_.img.image;
    const vk::Image rspec_img = raw_spec_.img.image;
    const vk::Image dping_img = diff_ping_.img.image;
    const vk::Image sping_img = spec_ping_.img.image;
    const vk::Image dh_cur_img = diff_hist_[cur_h].img.image;
    const vk::Image dh_prv_img = diff_hist_[prev_h].img.image;
    const vk::Image sh_cur_img = spec_hist_[cur_h].img.image;
    const vk::Image sh_prv_img = spec_hist_[prev_h].img.image;
    const vk::Image gb_cur_img = gbuf_hist_[cur_h].img.image;
    const vk::Image gb_prv_img = gbuf_hist_[prev_h].img.image;

    const vk::ImageLayout rdiff_old = raw_diff_.layout;
    const vk::ImageLayout rspec_old = raw_spec_.layout;
    const vk::ImageLayout dping_old = diff_ping_.layout;
    const vk::ImageLayout sping_old = spec_ping_.layout;
    const vk::ImageLayout dh_cur_old = diff_hist_[cur_h].layout;
    const vk::ImageLayout sh_cur_old = spec_hist_[cur_h].layout;
    const vk::ImageLayout gb_cur_old = gbuf_hist_[cur_h].layout;

    // Deterministic end-of-frame layouts tracked on producer thread
    raw_diff_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    raw_spec_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (num_atrous > 0u) {
        diff_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        spec_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    diff_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    spec_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (need_prime) {
        diff_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        spec_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gbuf_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    const vk::DescriptorSet set2_ds = has_bindless ? bindless_->DescriptorSet() : fallback_set2_;
    const std::array<vk::DescriptorSet, 3> trace_sets{slot.trace_set0, empty_set1_, set2_ds};
    const std::array<vk::DescriptorSet, 3> spec_sets{slot.spec_trace_set0, empty_set1_, set2_ds};
    const vk::Pipeline tr_p = *trace_pipe_;
    const vk::PipelineLayout tr_pl = *trace_pipe_layout_;
    const vk::Pipeline sp_p = *spec_trace_pipe_;
    const vk::PipelineLayout sp_pl = *spec_trace_pipe_layout_;
    const vk::Pipeline rt_p = *restir_temp_pipe_;
    const vk::PipelineLayout rt_pl = *restir_temp_pipe_layout_;
    const vk::DescriptorSet rt_ds = slot.restir_temp_set0;
    const vk::Pipeline rs_p = *restir_spat_pipe_;
    const vk::PipelineLayout rs_pl = *restir_spat_pipe_layout_;
    const vk::DescriptorSet rs_ds = slot.restir_spat_set0;
    const vk::Pipeline dt_p = *denoise_temp_pipe_;
    const vk::PipelineLayout dt_pl = *denoise_temp_pipe_layout_;
    const vk::DescriptorSet dt_ds = slot.denoise_temp_set0;
    const vk::Pipeline at_p = *atrous_pipe_;
    const vk::PipelineLayout at_pl = *atrous_pipe_layout_;
    const auto at_ds = slot.atrous_set0;
    const vk::PipelineLayout cp_pl = *comp_pipe_layout_;
    const vk::DescriptorSet cp_ds = slot.comp_set0;
    const u32 gx = (half_w_ + 7u) >> 3u;
    const u32 gy = (half_h_ + 7u) >> 3u;

    RtPathTracerCompPush comp_pc{};
    std::memcpy(comp_pc.cur_inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(comp_pc.cur_inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(comp_pc.cur_inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(comp_pc.cur_proj, in.cam.proj.data(), 16u);
    comp_pc.inv_half_w = 1.0f / float(half_w_);
    comp_pc.inv_half_h = 1.0f / float(half_h_);
    comp_pc.jitter_x = in.cam.jitter[0] / float(w);
    comp_pc.jitter_y = in.cam.jitter[1] / float(h);
    comp_pc.bounce_intensity = in.bounce_intensity;
    comp_pc.max_dist = 140.0f;
    comp_pc.dark_floor = dark_floor;
    const u32 gloss_min_u8 = static_cast<u32>(
        std::clamp(static_cast<int>(spec_gloss_min * 255.0f + 0.5f), 1, 255));
    const u32 spec_scale_u8 = static_cast<u32>(
        std::clamp(static_cast<int>(spec_intensity * 100.0f + 0.5f), 0, 255));
    comp_pc.flags = kRtPtCompFlagHasDepth | kRtPtCompFlagHasSpecScale |
                    (gloss_min_u8 << 8u) | (spec_scale_u8 << 16u) |
                    ((in.debug_mode == static_cast<int>(RtPathTracerDebugMode::Split))
                         ? kRtPtCompFlagSplitRight
                         : 0u);

    // Ensure main HDR target is ColorAttachmentOptimal before Pass 6 composite
    if (!use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                         vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime_.FlushBarriers();
    }

    scheduler_.Record([qpool, st_h, hg_keys_h, need_prime, res_w_h, res_h_h, res_h_sz, num_atrous,
                       has_full_hdr, hdr_vk_img,
                       rdiff_img, rspec_img, dping_img, sping_img, dh_cur_img, dh_prv_img,
                       sh_cur_img, sh_prv_img, gb_cur_img, gb_prv_img, rdiff_old, rspec_old,
                       dping_old, sping_old, dh_cur_old, sh_cur_old, gb_cur_old, tr_p, tr_pl,
                       trace_sets, sp_p, sp_pl, spec_sets, rt_p, rt_pl, rt_ds, rs_p, rs_pl, rs_ds,
                       dt_p, dt_pl, dt_ds, at_p, at_pl, at_ds, comp_pipe, cp_pl, cp_ds, comp_pc,
                       hdr_view, w, h, gx, gy](vk::CommandBuffer cmd) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto fs_st = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto cs_wr = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
        const auto ssbo_rw =
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite;

        if (qpool) {
            cmd.resetQueryPool(qpool, 0u, kQueriesPerFrame);
        }
        cmd.fillBuffer(st_h, 0u, 512u, 0u);
        if (need_prime) {
            cmd.fillBuffer(res_h_h, 0u, res_h_sz, 0u);
        }

        // Pre-Pass 1 barriers (covers prior frame's reads/writes, TLAS, Hash Grid, and fillBuffer)
        std::array<vk::ImageMemoryBarrier2, 5> b0{};
        u32 n0 = 0u;
        b0[n0++] = MakeImgBarrier(rspec_img, rspec_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        b0[n0++] = MakeImgBarrier(gb_cur_img, gb_cur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        if (need_prime) {
            b0[n0++] = MakeImgBarrier(dh_prv_img, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            b0[n0++] = MakeImgBarrier(sh_prv_img, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            b0[n0++] = MakeImgBarrier(gb_prv_img, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
        }
        const vk::MemoryBarrier2 mb0{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = ssbo_rw | vk::AccessFlagBits2::eUniformRead |
                             vk::AccessFlagBits2::eShaderSampledRead |
                             vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmd.pipelineBarrier2({
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb0,
            .imageMemoryBarrierCount = n0,
            .pImageMemoryBarriers = b0.data(),
        });

        // Pass 1: Diffuse GI Tracer + Hash Grid R/W
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 0u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, tr_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tr_pl, 0u,
                               static_cast<u32>(trace_sets.size()), trace_sets.data(), 0u, nullptr);
        cmd.dispatch(gx, gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 1u);

        // Single merged barrier feeds BOTH ReSTIR Temporal (gb_cur, gi_res_work) AND Specular
        // Tracer (hg_keys RAW + full-res pre-PT HDR read) -> ZERO extra barrier, ZERO VRAM copy!
        std::array<vk::ImageMemoryBarrier2, 2> b1_imgs{};
        u32 n_b1 = 0u;
        b1_imgs[n_b1++] = MakeImgBarrier(gb_cur_img, vk::ImageLayout::eGeneral,
                                         vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd);
        if (has_full_hdr) {
            b1_imgs[n_b1++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rd,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = hdr_vk_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        const std::array<vk::BufferMemoryBarrier2, 2> bb1{{
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = ssbo_rw, .buffer = res_w_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = hg_keys_h, .offset = 0u, .size = VK_WHOLE_SIZE},
        }};
        cmd.pipelineBarrier2({
            .bufferMemoryBarrierCount = static_cast<u32>(bb1.size()),
            .pBufferMemoryBarriers = bb1.data(),
            .imageMemoryBarrierCount = n_b1,
            .pImageMemoryBarriers = b1_imgs.data(),
        });

        // Pass 2 + Overlapped Specular Trace: 100% disjoint writes -> ZERO barrier between them!
        // ALU/bandwidth-bound ReSTIR GI Temporal overlaps with RT-Core-bound GGX Specular on SMs.
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 2u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, rt_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, rt_pl, 0u, 1u, &rt_ds, 0u, nullptr);
        cmd.dispatch(gx, gy, 1u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, sp_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, sp_pl, 0u,
                               static_cast<u32>(spec_sets.size()), spec_sets.data(), 0u, nullptr);
        cmd.dispatch(gx, gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 3u);

        std::array<vk::ImageMemoryBarrier2, 3> b2_imgs{};
        u32 n_b2 = 0u;
        b2_imgs[n_b2++] = MakeImgBarrier(rdiff_img, rdiff_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        b2_imgs[n_b2++] = MakeImgBarrier(rspec_img, vk::ImageLayout::eGeneral,
                                         vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
        if (has_full_hdr) {
            b2_imgs[n_b2++] = {
                .srcStageMask = cs_st,
                .srcAccessMask = {},
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = hdr_vk_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        const std::array<vk::BufferMemoryBarrier2, 2> bb2{{
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = res_w_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            {.srcStageMask = cs_st, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .dstStageMask = cs_st, .dstAccessMask = cs_wr, .buffer = res_h_h, .offset = 0u, .size = VK_WHOLE_SIZE},
        }};
        cmd.pipelineBarrier2({
            .bufferMemoryBarrierCount = static_cast<u32>(bb2.size()),
            .pBufferMemoryBarriers = bb2.data(),
            .imageMemoryBarrierCount = n_b2,
            .pImageMemoryBarriers = b2_imgs.data(),
        });

        // Pass 3: Bitterli Pairwise-MIS Spatial ReSTIR GI + Opaque Confirmation Ray
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 4u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, rs_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, rs_pl, 0u, 1u, &rs_ds, 0u, nullptr);
        cmd.dispatch(gx, gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 5u);

        const std::array<vk::ImageMemoryBarrier2, 3> b3{{
            MakeImgBarrier(rdiff_img, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(dh_cur_img, dh_cur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(sh_cur_img, sh_cur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmd.pipelineBarrier2({
            .imageMemoryBarrierCount = static_cast<u32>(b3.size()),
            .pImageMemoryBarriers = b3.data(),
        });

        // Pass 4: Dual-Channel Temporal Accumulation (Diffuse + Parallax Virtual-Hit Specular)
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 6u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, dt_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, dt_pl, 0u, 1u, &dt_ds, 0u, nullptr);
        cmd.dispatch(gx, gy, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 7u);

        // Pass 5: Unified Dual-Channel Joint-Bilateral A-Trous (0=Raw, 1=Light/RR, 3=Full)
        if (num_atrous == 0u) {
            const std::array<vk::ImageMemoryBarrier2, 2> b4_raw{{
                MakeImgBarrier(dh_cur_img, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, fs_st | cs_st, cs_rd),
                MakeImgBarrier(sh_cur_img, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, fs_st | cs_st, cs_rd),
            }};
            cmd.pipelineBarrier2({
                .imageMemoryBarrierCount = static_cast<u32>(b4_raw.size()),
                .pImageMemoryBarriers = b4_raw.data(),
            });
            if (qpool) {
                cmd.writeTimestamp2(cs_st, qpool, 8u);
                cmd.writeTimestamp2(cs_st, qpool, 9u);
            }
        } else {
            const std::array<vk::ImageMemoryBarrier2, 4> b4{{
                MakeImgBarrier(dh_cur_img, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(sh_cur_img, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(dping_img, dping_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
                MakeImgBarrier(sping_img, sping_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmd.pipelineBarrier2({
                .imageMemoryBarrierCount = static_cast<u32>(b4.size()),
                .pImageMemoryBarriers = b4.data(),
            });

            if (qpool) cmd.writeTimestamp2(cs_st, qpool, 8u);
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);

            const RtPathTracerAtrousPush at0_pc{1u, 0u, 1.35f, 1.85f};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[0], 0u, nullptr);
            cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(at0_pc), &at0_pc);
            cmd.dispatch(gx, gy, 1u);

            if (num_atrous >= 3u) {
                const std::array<vk::ImageMemoryBarrier2, 4> ba1{{
                    MakeImgBarrier(dping_img, vk::ImageLayout::eGeneral,
                                   vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                    MakeImgBarrier(sping_img, vk::ImageLayout::eGeneral,
                                   vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                    MakeImgBarrier(rdiff_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                                   vk::ImageLayout::eGeneral, cs_st, cs_wr),
                    MakeImgBarrier(rspec_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                                   vk::ImageLayout::eGeneral, cs_st, cs_wr),
                }};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = ba1.data()});

                const RtPathTracerAtrousPush at1_pc{2u, 1u, 1.15f, 1.45f};
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[1], 0u, nullptr);
                cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(at1_pc), &at1_pc);
                cmd.dispatch(gx, gy, 1u);

                const std::array<vk::ImageMemoryBarrier2, 4> ba2{{
                    MakeImgBarrier(rdiff_img, vk::ImageLayout::eGeneral,
                                   vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                    MakeImgBarrier(rspec_img, vk::ImageLayout::eGeneral,
                                   vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                    MakeImgBarrier(dping_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                                   vk::ImageLayout::eGeneral, cs_st, cs_wr),
                    MakeImgBarrier(sping_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                                   vk::ImageLayout::eGeneral, cs_st, cs_wr),
                }};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = ba2.data()});

                const RtPathTracerAtrousPush at2_pc{4u, 2u, 0.95f, 1.10f};
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[2], 0u, nullptr);
                cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(at2_pc), &at2_pc);
                cmd.dispatch(gx, gy, 1u);
            }
            if (qpool) cmd.writeTimestamp2(cs_st, qpool, 9u);

            const std::array<vk::ImageMemoryBarrier2, 2> b5{{
                MakeImgBarrier(dping_img, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, fs_st | cs_st, cs_rd),
                MakeImgBarrier(sping_img, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, fs_st | cs_st, cs_rd),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = b5.data()});
        }

        // Pass 6: Full-Res Joint-Bilateral Bloodborne PBR Additive Composite
        if (qpool) cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eColorAttachmentOutput, qpool, 10u);
        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmd.beginRendering({
            .renderArea = {{0, 0}, {w, h}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        });
        cmd.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f});
        cmd.setScissor(0u, vk::Rect2D{{0, 0}, {w, h}});
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, comp_pipe);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, cp_pl, 0u, 1u, &cp_ds, 0u, nullptr);
        cmd.pushConstants(cp_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(comp_pc), &comp_pc);
        cmd.draw(3u, 1u, 0u, 0u);
        cmd.endRendering();
        if (qpool) cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eColorAttachmentOutput, qpool, 11u);
    });

    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    scheduler_.GetDynamicState().Invalidate();

    const u64 cur_tick = scheduler_.CurrentTick();
    slot.last_used_tick = cur_tick;
    slot.timing_pending = true;
    last_submit_tick_ = cur_tick;
    rt_accel_.NoteConsumerSubmitTick(cur_tick);
    if (has_hg) {
        rt_hash_grid_->NoteConsumerSubmitTick(cur_tick);
    }

    prev_cam_ = in.cam;
    last_cam_ = in.cam;
    has_prev_cam_ = true;
    was_active_ = true;
    ran_this_frame_ = true;
    stats_.active = true;
    stats_.mode = static_cast<u8>(mode);
    stats_.debug_mode = static_cast<u8>(in.debug_mode);
    stats_.half_w = half_w_;
    stats_.half_h = half_h_;
    stats_.vram_bytes = total_vram_bytes_;
    PublishStats();
    return true;
}

bool VkPathTracerPass::ExecuteDebugBlit(int debug_mode, float bounce_intensity,
                                        vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                        vk::Image proxy_img, vk::ImageLayout proxy_restore_layout,
                                        u32 width, u32 height, vk::ImageView fallback_depth_view,
                                        vk::ImageLayout fallback_depth_layout) {
    if (debug_mode < 2 || debug_mode > 5 || !ran_this_frame_ || !hdr_rt_view || !diff_ping_.view ||
        !spec_ping_.view || width == 0u || height == 0u) {
        return false;
    }
    const vk::Pipeline dbg_pipe = GetOrCreateCompositePipeline(hdr_format, /*opaque_debug=*/true);
    if (!dbg_pipe) {
        return false;
    }

    const u32 cur_h = hist_slot_ & 1u;
    auto& slot = ring_[active_ring_slot_];
    const vk::Device dev = instance_.GetDevice();
    const bool has_dep = (fallback_depth_view != VK_NULL_HANDLE);

    const vk::DescriptorImageInfo dping_r{
        VK_NULL_HANDLE,
        (last_atrous_passes_ == 0u && diff_hist_[cur_h].view) ? *diff_hist_[cur_h].view
                                                              : *diff_ping_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sping_r{
        VK_NULL_HANDLE,
        (last_atrous_passes_ == 0u && spec_hist_[cur_h].view) ? *spec_hist_[cur_h].view
                                                              : *spec_ping_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dep_ii{
        VK_NULL_HANDLE, has_dep ? fallback_depth_view : *dummy_rgba_img_.view,
        has_dep ? fallback_depth_layout : vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dum_ii{VK_NULL_HANDLE, *dummy_rgba_img_.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const std::array<vk::WriteDescriptorSet, 10> ws{{
        {.dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dping_r},
        {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &sping_r},
        {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gb_cr},
        {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dum_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dum_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dum_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dum_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
    }};
    dev.updateDescriptorSets(ws, {});

    RtPathTracerCompPush pc{};
    std::memcpy(pc.cur_inv_view_row0, &last_cam_.inv_view[0], 16u);
    std::memcpy(pc.cur_inv_view_row1, &last_cam_.inv_view[4], 16u);
    std::memcpy(pc.cur_inv_view_row2, &last_cam_.inv_view[8], 16u);
    std::memcpy(pc.cur_proj, last_cam_.proj.data(), 16u);
    pc.inv_half_w = 1.0f / float(std::max(half_w_, 1u));
    pc.inv_half_h = 1.0f / float(std::max(half_h_, 1u));
    pc.bounce_intensity = bounce_intensity;
    pc.max_dist = 140.0f;
    pc.dark_floor = 0.0f;
    pc.flags = ((static_cast<u32>(debug_mode) & 0x0Fu) << 1u) | (has_dep ? kRtPtCompFlagHasDepth : 0u);

    const vk::PipelineLayout pl = *comp_pipe_layout_;
    const vk::DescriptorSet ds = slot.debug_set0;
    scheduler_.EndRendering();

    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_Ssgi);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x3E003E02ULL, width, height, static_cast<u32>(debug_mode)),
                   [width, height, debug_mode] {
                       return fmt::format("RT:PathTracingDebug (mode={}) {}x{}", debug_mode, width,
                                          height);
                   });
    }
    scheduler_.Record([dbg_pipe, pl, ds, pc, hdr_rt_view, proxy_img, proxy_restore_layout, width,
                       height](vk::CommandBuffer cmd) {
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const auto b_in = MakeImgBarrier(proxy_img, proxy_restore_layout,
                                             vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b_in});
        }
        const vk::RenderingAttachmentInfo att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmd.beginRendering({
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &att,
        });
        cmd.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmd.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, dbg_pipe);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pl, 0u, 1u, &ds, 0u, nullptr);
        cmd.pushConstants(pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(pc), &pc);
        cmd.draw(3u, 1u, 0u, 0u);
        cmd.endRendering();
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const auto b_out = MakeImgBarrier(proxy_img, vk::ImageLayout::eColorAttachmentOptimal,
                                              proxy_restore_layout,
                                              vk::PipelineStageFlagBits2::eComputeShader |
                                                  vk::PipelineStageFlagBits2::eFragmentShader,
                                              vk::AccessFlagBits2::eShaderSampledRead);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b_out});
        }
    });
    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    scheduler_.GetDynamicState().Invalidate();
    last_submit_tick_ = scheduler_.CurrentTick();
    return true;
}

// =================================================================================================
// Standalone Live Vulkan GPU Self-Test (`tests/test_rt_path_tracer.cpp`)
// =================================================================================================
VkPathTracerPass::SelfTestReport VkPathTracerPass::RunGpuSelfTest() {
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
        rep.failure_reason = "EnsureTargets(64,64) failed";
        return rep;
    }

    const vk::Device dev = instance_.GetDevice();
    auto get_bda = [&](VkBuffer b) -> u64 {
        return dev.getBufferAddress({.buffer = vk::Buffer{b}});
    };

    // Build a 2-triangle wall at z=+4.0 (world X in [-6..+6], Y in [-4..+6], lit by local light at (0,1,2))
    struct Vtx {
        float x, y, z;
    };
    const std::array<Vtx, 4> verts{{
        {-6.0f, -4.0f, 4.0f},
        {6.0f, -4.0f, 4.0f},
        {6.0f, 6.0f, 4.0f},
        {-6.0f, 6.0f, 4.0f},
    }};
    const std::array<u32, 6> idxs{0u, 1u, 2u, 0u, 2u, 3u};

    auto vb = CreateOwnedBuffer(sizeof(verts),
                                vk::BufferUsageFlagBits::eStorageBuffer |
                                    vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                    vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                                "RTPTTest:VB", true);
    auto ib = CreateOwnedBuffer(sizeof(idxs),
                                vk::BufferUsageFlagBits::eStorageBuffer |
                                    vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                    vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                                "RTPTTest:IB", true);
    std::memcpy(vb.mapped, verts.data(), sizeof(verts));
    std::memcpy(ib.mapped, idxs.data(), sizeof(idxs));

    const vk::AccelerationStructureGeometryKHR blas_geom{
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {
            .triangles = vk::AccelerationStructureGeometryTrianglesDataKHR{
                .vertexFormat = vk::Format::eR32G32B32Sfloat,
                .vertexData = {.deviceAddress = get_bda(vb.handle)},
                .vertexStride = sizeof(Vtx),
                .maxVertex = 3u,
                .indexType = vk::IndexType::eUint32,
                .indexData = {.deviceAddress = get_bda(ib.handle)},
            },
        },
        .flags = vk::GeometryFlagBitsKHR::eOpaque,
    };
    vk::AccelerationStructureBuildGeometryInfoKHR blas_binfo{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &blas_geom,
    };
    const u32 prim_cnt = 2u;
    const auto blas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, blas_binfo, prim_cnt);
    auto blas_buf = CreateOwnedBuffer(blas_sz.accelerationStructureSize,
                                      vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                          vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                      "RTPTTest:BLAS", false);
    auto [br, blas] = dev.createAccelerationStructureKHRUnique({
        .buffer = vk::Buffer{blas_buf.handle},
        .size = blas_sz.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
    });
    const u64 blas_bda = dev.getAccelerationStructureAddressKHR({.accelerationStructure = *blas});

    vk::AccelerationStructureInstanceKHR inst{};
    inst.transform.matrix[0][0] = 1.0f;
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.instanceCustomIndex = 0u;
    inst.mask = 0x01u;
    inst.flags = VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
    inst.accelerationStructureReference = blas_bda;
    auto inst_buf = CreateOwnedBuffer(sizeof(inst),
                                      vk::BufferUsageFlagBits::eStorageBuffer |
                                          vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                          vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                                      "RTPTTest:Inst", true);
    std::memcpy(inst_buf.mapped, &inst, sizeof(inst));

    const vk::AccelerationStructureGeometryKHR tlas_geom{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {
            .instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                .arrayOfPointers = VK_FALSE,
                .data = {.deviceAddress = get_bda(inst_buf.handle)},
            },
        },
    };
    vk::AccelerationStructureBuildGeometryInfoKHR tlas_binfo{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &tlas_geom,
    };
    const u32 inst_cnt = 1u;
    const auto tlas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, tlas_binfo, inst_cnt);
    auto tlas_buf = CreateOwnedBuffer(tlas_sz.accelerationStructureSize,
                                      vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                          vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                      "RTPTTest:TLAS", false);
    auto [tr, tlas] = dev.createAccelerationStructureKHRUnique({
        .buffer = vk::Buffer{tlas_buf.handle},
        .size = tlas_sz.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
    });
    const u64 scratch_sz = std::max(blas_sz.buildScratchSize, tlas_sz.buildScratchSize) + 512u;
    auto scratch = CreateOwnedBuffer(scratch_sz,
                                     vk::BufferUsageFlagBits::eStorageBuffer |
                                         vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                     "RTPTTest:Scratch", false);
    const u64 scratch_bda = (get_bda(scratch.handle) + 255ull) & ~255ull;

    // Build synthetic RtInstanceMeta, 1 warm local light at (0, 1, 2), and Hash Grid SSBOs
    RtInstanceMeta meta{};
    meta.vb_bda = get_bda(vb.handle);
    meta.ib_bda = get_bda(ib.handle);
    meta.vb_stride = static_cast<u16>(sizeof(Vtx));
    meta.flags = kRtMetaFlagIndexU32;
    meta.max_vertex = 3u;
    meta.mask_and_alpha = 0xFFFF0001u;
    auto meta_buf = CreateOwnedBuffer(sizeof(meta), vk::BufferUsageFlagBits::eStorageBuffer,
                                      "RTPTTest:Meta", true);
    std::memcpy(meta_buf.mapped, &meta, sizeof(meta));

    struct TestClusterLight {
        float pos_view_radius[4];
        float pos_world_inv_r2[4];
        float diff_color_spec_exp[4];
        float spec_color_rim_scale[4];
        float spot_dir_cos[4];
        u32 meta[4];
    };
    TestClusterLight cl{};
    cl.pos_view_radius[0] = 0.0f; cl.pos_view_radius[1] = 1.0f; cl.pos_view_radius[2] = 2.0f; cl.pos_view_radius[3] = 10.0f;
    cl.pos_world_inv_r2[0] = 0.0f; cl.pos_world_inv_r2[1] = 1.0f; cl.pos_world_inv_r2[2] = 2.0f; cl.pos_world_inv_r2[3] = 0.01f;
    cl.diff_color_spec_exp[0] = 6.0f; cl.diff_color_spec_exp[1] = 3.0f; cl.diff_color_spec_exp[2] = 1.0f; cl.diff_color_spec_exp[3] = 16.0f;
    cl.spec_color_rim_scale[0] = 6.0f; cl.spec_color_rim_scale[1] = 3.0f; cl.spec_color_rim_scale[2] = 1.0f; cl.spec_color_rim_scale[3] = 0.0f;
    cl.meta[0] = 0u; // PtPhys
    auto lights_buf = CreateOwnedBuffer(sizeof(cl), vk::BufferUsageFlagBits::eStorageBuffer,
                                        "RTPTTest:Lights", true);
    std::memcpy(lights_buf.mapped, &cl, sizeof(cl));

    // Tiny 256-slot test Hash Grid (`cap_mask = 255`) so the self-test also verifies live Hash Grid write + read!
    constexpr u32 kTestHgCap = 256u;
    auto hg_keys = CreateOwnedBuffer(kTestHgCap * 4u,
                                     vk::BufferUsageFlagBits::eStorageBuffer |
                                         vk::BufferUsageFlagBits::eTransferDst,
                                     "RTPTTest:HgKeys", false);
    auto hg_acc = CreateOwnedBuffer(kTestHgCap * 16u,
                                    vk::BufferUsageFlagBits::eStorageBuffer |
                                        vk::BufferUsageFlagBits::eTransferDst,
                                    "RTPTTest:HgAcc", false);
    auto hg_res = CreateOwnedBuffer(kTestHgCap * 16u,
                                    vk::BufferUsageFlagBits::eStorageBuffer |
                                        vk::BufferUsageFlagBits::eTransferDst,
                                    "RTPTTest:HgRes", false);

    // Synthetic G-Buffer images: flat glossy floor at z=2.0 facing +Z toward the lit wall at z=4.0!
    // Wait: camera is at (0, 0, 0) looking +Z -> floor pixel at (x, y, z=2.0) has normal (0, 0, -1)
    // facing the camera, OR normal (0, 0.707, 0.707) tilted slightly toward the wall at z=4.0!
    // Better: floor at Y=0, camera at (0, 2, -2) looking along +Z (so wall at z=+4 is right in front!).
    // Even simpler: camera at (0, 0, 0) looking +Z; surface at z=2.0 with normal N=(0, 1, 0) looking
    // upward, and place a horizontal lit ceiling/wall at Y=+2.0 right above it!
    // Let's keep our wall at z=+4.0 AND give the receiver pixel a normal N=(0, 0.1, 0.995)? No,
    // NdotV must be >= 0 so V=(0,0,-1) requires N.z < 0!
    // So place the lit wall BEHIND the camera at z = -4.0 (facing +Z, toward the receiver at z=+2.0)!
    // Then receiver at (0, 0, +2.0) with N = (0, 0, -1) faces BOTH camera (0,0,0) AND the lit wall at z=-4.0!
    // Mirror reflection of V=(0,0,-1) around N=(0,0,-1) is R=(0,0,-1) -> hits wall at z=-4.0 straight on!
    // Cosine hemisphere around N=(0,0,-1) hits wall at z=-4.0 straight on!
    const std::array<Vtx, 4> back_verts{{
        {-8.0f, -6.0f, -4.0f},
        {8.0f, -6.0f, -4.0f},
        {8.0f, 6.0f, -4.0f},
        {-8.0f, 6.0f, -4.0f},
    }};
    std::memcpy(vb.mapped, back_verts.data(), sizeof(back_verts));
    cl.pos_world_inv_r2[2] = -2.0f; // Light in front of the wall at z=-2.0 (2 m from wall!)
    cl.pos_view_radius[2] = -2.0f;
    std::memcpy(lights_buf.mapped, &cl, sizeof(cl));

    // Build BLAS -> barrier (READ | WRITE!) -> TLAS
    blas_binfo.dstAccelerationStructure = *blas;
    blas_binfo.scratchData.deviceAddress = scratch_bda;
    tlas_binfo.dstAccelerationStructure = *tlas;
    tlas_binfo.scratchData.deviceAddress = scratch_bda;
    const vk::AccelerationStructureBuildRangeInfoKHR blas_rng{.primitiveCount = 2u};
    const vk::AccelerationStructureBuildRangeInfoKHR tlas_rng{.primitiveCount = 1u};

    auto dep_img = CreateOwnedImage(kW, kH, vk::Format::eR16G16B16A16Sfloat, "RTPTTest:Dep");
    auto nrm_img = CreateOwnedImage(kW, kH, vk::Format::eR16G16B16A16Sfloat, "RTPTTest:Nrm");
    auto mat_img = CreateOwnedImage(kW, kH, vk::Format::eR16G16B16A16Sfloat, "RTPTTest:Mat");
    auto g0_img = CreateOwnedImage(kW, kH, vk::Format::eR16G16B16A16Sfloat, "RTPTTest:G0");
    auto rb_diff = CreateOwnedBuffer(half_w_ * half_h_ * 8u, vk::BufferUsageFlagBits::eTransferDst,
                                     "RTPTTest:RbDiff", true);
    auto rb_spec = CreateOwnedBuffer(half_w_ * half_h_ * 8u, vk::BufferUsageFlagBits::eTransferDst,
                                     "RTPTTest:RbSpec", true);

    scheduler_.Record([&](vk::CommandBuffer cmd) {
        const vk::AccelerationStructureBuildRangeInfoKHR* brp = &blas_rng;
        cmd.buildAccelerationStructuresKHR(1u, &blas_binfo, &brp);
        const vk::MemoryBarrier2 b_as{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b_as});
        const vk::AccelerationStructureBuildRangeInfoKHR* trp = &tlas_rng;
        cmd.buildAccelerationStructuresKHR(1u, &tlas_binfo, &trp);

        cmd.fillBuffer(vk::Buffer{hg_keys.handle}, 0u, kTestHgCap * 4u, 0u);
        cmd.fillBuffer(vk::Buffer{hg_acc.handle}, 0u, kTestHgCap * 16u, 0u);
        cmd.fillBuffer(vk::Buffer{hg_res.handle}, 0u, kTestHgCap * 16u, 0u);

        const std::array<vk::ImageMemoryBarrier2, 4> to_dst{{
            MakeImgBarrier(dep_img.img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(nrm_img.img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(mat_img.img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(g0_img.img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite),
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = to_dst.data()});

        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        // proj_z = 1.0, proj_w = -0.5 -> d_raw = 0.75 => z_lin = -0.5 / (0.75 - 1.0) = 2.0 m!
        const vk::ClearColorValue c_dep{std::array<float, 4>{0.75f, 0.0f, 0.0f, 0.0f}};
        // Normal (0, 0, -1) encoded as N*0.5 + 0.5 = (0.5, 0.5, 0.0)
        const vk::ClearColorValue c_nrm{std::array<float, 4>{0.5f, 0.5f, 0.0f, 0.0f}};
        // Gloss = 0.90 (mirror-like wet floor)
        const vk::ClearColorValue c_mat{std::array<float, 4>{0.90f, 0.0f, 0.0f, 0.0f}};
        const vk::ClearColorValue c_g0{std::array<float, 4>{0.8f, 0.8f, 0.8f, 0.0f}};
        cmd.clearColorImage(dep_img.img.image, vk::ImageLayout::eTransferDstOptimal, &c_dep, 1u, &rng);
        cmd.clearColorImage(nrm_img.img.image, vk::ImageLayout::eTransferDstOptimal, &c_nrm, 1u, &rng);
        cmd.clearColorImage(mat_img.img.image, vk::ImageLayout::eTransferDstOptimal, &c_mat, 1u, &rng);
        cmd.clearColorImage(g0_img.img.image, vk::ImageLayout::eTransferDstOptimal, &c_g0, 1u, &rng);

        const std::array<vk::ImageMemoryBarrier2, 4> to_ro{{
            MakeImgBarrier(dep_img.img.image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(nrm_img.img.image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(mat_img.img.image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(g0_img.img.image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead),
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = to_ro.data()});
    });
    scheduler_.Finish();

    // Run 2 consecutive Path Tracer frames to test temporal ReSTIR GI + dual-channel denoiser + Hash Grid write
    auto run_frame = [&](u32 fidx, float& out_diff_luma, float& out_spec_luma) {
        auto& slot = ring_[fidx % kFramesInFlight];
        hist_slot_ ^= 1u;
        const u32 cur_h = hist_slot_ & 1u;
        const u32 prev_h = cur_h ^ 1u;

        RtPathTracerUbo ubo{};
        ubo.cur_inv_view_row0[0] = 1.0f;
        ubo.cur_inv_view_row1[1] = 1.0f;
        ubo.cur_inv_view_row2[2] = 1.0f;
        ubo.cur_view_row0[0] = 1.0f;
        ubo.cur_view_row1[1] = 1.0f;
        ubo.cur_view_row2[2] = 1.0f;
        ubo.cur_proj[0] = 1.0f; ubo.cur_proj[1] = 1.0f; ubo.cur_proj[2] = 1.0f; ubo.cur_proj[3] = -0.5f;
        std::memcpy(ubo.prev_view_row0, ubo.cur_view_row0, 16u);
        std::memcpy(ubo.prev_view_row1, ubo.cur_view_row1, 16u);
        std::memcpy(ubo.prev_view_row2, ubo.cur_view_row2, 16u);
        std::memcpy(ubo.prev_proj, ubo.cur_proj, 16u);
        ubo.jitter_inv_half[2] = 1.0f / float(half_w_);
        ubo.jitter_inv_half[3] = 1.0f / float(half_h_);
        ubo.prev_jitter_inv_full[2] = 1.0f / float(kW);
        ubo.prev_jitter_inv_full[3] = 1.0f / float(kH);
        ubo.dims[0] = half_w_; ubo.dims[1] = half_h_; ubo.dims[2] = kW; ubo.dims[3] = kH;
        ubo.params0[0] = kRtPtFlagHasClusterLights | kRtPtFlagHasHashGridRead |
                         kRtPtFlagHasHashGridWrite | ((fidx > 0u) ? kRtPtFlagHistValid : 0u);
        ubo.params0[1] = fidx + 1u;
        ubo.params0[2] = 1u;
        ubo.params1[1] = 64u;
        ubo.params1[2] = kTestHgCap - 1u;
        ubo.params1[3] = 4u;
        ubo.tunings0[0] = 64.0f; ubo.tunings0[1] = 0.10f; ubo.tunings0[2] = 0.35f; ubo.tunings0[3] = 0.55f;
        ubo.tunings1[0] = 8.0f;  ubo.tunings1[1] = 16.0f; ubo.tunings1[2] = 10.0f; ubo.tunings1[3] = 8.0f;
        ubo.tunings2[0] = 12.0f; ubo.tunings2[1] = 1.0f;  ubo.tunings2[2] = 0.008f;
        std::memcpy(slot.ubo.mapped, &ubo, sizeof(ubo));

        const vk::AccelerationStructureKHR tlas_h = *tlas;
        const vk::WriteDescriptorSetAccelerationStructureKHR tas{
            .accelerationStructureCount = 1u,
            .pAccelerationStructures = &tlas_h,
        };
        const vk::DescriptorBufferInfo m_bi{vk::Buffer{meta_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo i_bi{vk::Buffer{inst_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo u_bi{vk::Buffer{slot.ubo.handle}, 0u, sizeof(ubo)};
        const vk::DescriptorBufferInfo l_bi{vk::Buffer{lights_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo d_bi{vk::Buffer{dummy_ssbo_.handle}, 0u, 256u};
        const vk::DescriptorBufferInfo hgk_bi{vk::Buffer{hg_keys.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo hga_bi{vk::Buffer{hg_acc.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo hgr_bi{vk::Buffer{hg_res.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo rw_bi{vk::Buffer{gi_res_work_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo rh_bi{vk::Buffer{gi_res_hist_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u, sizeof(RtPathTracerGpuCounters)};
        const vk::DescriptorBufferInfo st_spec_bi{vk::Buffer{slot.stats_buf.handle}, 256u, 32u};
        const vk::DescriptorImageInfo dep_i{VK_NULL_HANDLE, *dep_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_i{VK_NULL_HANDLE, *nrm_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo mat_i{VK_NULL_HANDLE, *mat_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g0_i{VK_NULL_HANDLE, *g0_img.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sp_i{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo sl_i{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo rd_g{VK_NULL_HANDLE, *raw_diff_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rd_r{VK_NULL_HANDLE, *raw_diff_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rs_g{VK_NULL_HANDLE, *raw_spec_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rs_r{VK_NULL_HANDLE, *raw_spec_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dp_g{VK_NULL_HANDLE, *diff_ping_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo spg_g{VK_NULL_HANDLE, *spec_ping_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo dh_cg{VK_NULL_HANDLE, *diff_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo dh_cr{VK_NULL_HANDLE, *diff_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dh_pr{VK_NULL_HANDLE, *diff_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sh_cg{VK_NULL_HANDLE, *spec_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo sh_cr{VK_NULL_HANDLE, *spec_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sh_pr{VK_NULL_HANDLE, *spec_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gb_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gb_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};

        std::array<vk::WriteDescriptorSet, 86> ws{};
        u32 wn = 0u;
        auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType dt, const vk::DescriptorBufferInfo* bi) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = dt, .pBufferInfo = bi};
        };
        auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType dt, const vk::DescriptorImageInfo* ii) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = dt, .pImageInfo = ii};
        };
        ws[wn++] = {.pNext = &tas, .dstSet = slot.trace_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &m_bi);
        pb(slot.trace_set0, 2u, vk::DescriptorType::eStorageBuffer, &i_bi);
        pb(slot.trace_set0, 3u, vk::DescriptorType::eUniformBuffer, &u_bi);
        pi(slot.trace_set0, 4u, vk::DescriptorType::eSampledImage, &dep_i);
        pi(slot.trace_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_i);
        pi(slot.trace_set0, 6u, vk::DescriptorType::eSampledImage, &mat_i);
        pi(slot.trace_set0, 7u, vk::DescriptorType::eSampledImage, &g0_i);
        pi(slot.trace_set0, 8u, vk::DescriptorType::eSampledImage, &g0_i);
        pi(slot.trace_set0, 9u, vk::DescriptorType::eSampler, &sp_i);
        pb(slot.trace_set0, 10u, vk::DescriptorType::eStorageBuffer, &l_bi);
        pb(slot.trace_set0, 11u, vk::DescriptorType::eStorageBuffer, &d_bi);
        pb(slot.trace_set0, 12u, vk::DescriptorType::eStorageBuffer, &d_bi);
        pb(slot.trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &hgk_bi);
        pb(slot.trace_set0, 14u, vk::DescriptorType::eStorageBuffer, &hga_bi);
        pb(slot.trace_set0, 15u, vk::DescriptorType::eStorageBuffer, &hgr_bi);
        pb(slot.trace_set0, 16u, vk::DescriptorType::eStorageBuffer, &rw_bi);
        pi(slot.trace_set0, 17u, vk::DescriptorType::eStorageImage, &gb_cg);
        pb(slot.trace_set0, 18u, vk::DescriptorType::eStorageBuffer, &st_bi);

        ws[wn++] = {.pNext = &tas, .dstSet = slot.spec_trace_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.spec_trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &m_bi);
        pb(slot.spec_trace_set0, 2u, vk::DescriptorType::eStorageBuffer, &i_bi);
        pb(slot.spec_trace_set0, 3u, vk::DescriptorType::eUniformBuffer, &u_bi);
        pi(slot.spec_trace_set0, 4u, vk::DescriptorType::eSampledImage, &dep_i);
        pi(slot.spec_trace_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_i);
        pi(slot.spec_trace_set0, 6u, vk::DescriptorType::eSampledImage, &mat_i);
        pi(slot.spec_trace_set0, 7u, vk::DescriptorType::eSampledImage, &g0_i);
        pi(slot.spec_trace_set0, 8u, vk::DescriptorType::eSampler, &sp_i);
        pb(slot.spec_trace_set0, 9u, vk::DescriptorType::eStorageBuffer, &l_bi);
        pb(slot.spec_trace_set0, 10u, vk::DescriptorType::eStorageBuffer, &d_bi);
        pb(slot.spec_trace_set0, 11u, vk::DescriptorType::eStorageBuffer, &d_bi);
        pb(slot.spec_trace_set0, 12u, vk::DescriptorType::eStorageBuffer, &hgk_bi);
        pb(slot.spec_trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &hgr_bi);
        pi(slot.spec_trace_set0, 14u, vk::DescriptorType::eStorageImage, &rs_g);
        pb(slot.spec_trace_set0, 15u, vk::DescriptorType::eStorageBuffer, &st_spec_bi);
        pi(slot.spec_trace_set0, 16u, vk::DescriptorType::eSampledImage, &g0_i);
        pi(slot.spec_trace_set0, 17u, vk::DescriptorType::eSampler, &sl_i);

        pb(slot.restir_temp_set0, 0u, vk::DescriptorType::eUniformBuffer, &u_bi);
        pi(slot.restir_temp_set0, 1u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.restir_temp_set0, 2u, vk::DescriptorType::eSampledImage, &gb_pr);
        pi(slot.restir_temp_set0, 3u, vk::DescriptorType::eSampler, &sp_i);
        pb(slot.restir_temp_set0, 4u, vk::DescriptorType::eStorageBuffer, &rw_bi);
        pb(slot.restir_temp_set0, 5u, vk::DescriptorType::eStorageBuffer, &rh_bi);
        pi(slot.restir_temp_set0, 6u, vk::DescriptorType::eSampledImage, &gb_cr);

        ws[wn++] = {.pNext = &tas, .dstSet = slot.restir_spat_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.restir_spat_set0, 1u, vk::DescriptorType::eUniformBuffer, &u_bi);
        pi(slot.restir_spat_set0, 2u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.restir_spat_set0, 3u, vk::DescriptorType::eSampler, &sp_i);
        pb(slot.restir_spat_set0, 4u, vk::DescriptorType::eStorageBuffer, &rw_bi);
        pb(slot.restir_spat_set0, 5u, vk::DescriptorType::eStorageBuffer, &rh_bi);
        pi(slot.restir_spat_set0, 6u, vk::DescriptorType::eStorageImage, &rd_g);
        pb(slot.restir_spat_set0, 7u, vk::DescriptorType::eStorageBuffer, &st_bi);

        pb(slot.denoise_temp_set0, 0u, vk::DescriptorType::eUniformBuffer, &u_bi);
        pi(slot.denoise_temp_set0, 1u, vk::DescriptorType::eSampledImage, &rd_r);
        pi(slot.denoise_temp_set0, 2u, vk::DescriptorType::eSampledImage, &rs_r);
        pi(slot.denoise_temp_set0, 3u, vk::DescriptorType::eSampledImage, &dh_pr);
        pi(slot.denoise_temp_set0, 4u, vk::DescriptorType::eSampledImage, &sh_pr);
        pi(slot.denoise_temp_set0, 5u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.denoise_temp_set0, 6u, vk::DescriptorType::eSampledImage, &gb_pr);
        pi(slot.denoise_temp_set0, 7u, vk::DescriptorType::eSampler, &sp_i);
        pi(slot.denoise_temp_set0, 8u, vk::DescriptorType::eSampler, &sl_i);
        pi(slot.denoise_temp_set0, 9u, vk::DescriptorType::eStorageImage, &dh_cg);
        pi(slot.denoise_temp_set0, 10u, vk::DescriptorType::eStorageImage, &sh_cg);
        pi(slot.denoise_temp_set0, 11u, vk::DescriptorType::eSampledImage, &gb_cr);

        pb(slot.atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &u_bi);
        pi(slot.atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &dh_cr);
        pi(slot.atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &sh_cr);
        pi(slot.atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &gb_cr);
        pi(slot.atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_i);
        pi(slot.atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &dp_g);
        pi(slot.atrous_set0[0], 6u, vk::DescriptorType::eStorageImage, &spg_g);
        dev.updateDescriptorSets(wn, ws.data(), 0u, nullptr);

        const u32 gx = (half_w_ + 7u) >> 3u;
        const u32 gy = (half_h_ + 7u) >> 3u;
        const std::array<vk::DescriptorSet, 3> tsets{slot.trace_set0, empty_set1_, fallback_set2_};
        const std::array<vk::DescriptorSet, 3> ssets{slot.spec_trace_set0, empty_set1_, fallback_set2_};
        const vk::ImageLayout rd_old = raw_diff_.layout;
        const vk::ImageLayout rs_old = raw_spec_.layout;
        const vk::ImageLayout dp_old = diff_ping_.layout;
        const vk::ImageLayout spg_old = spec_ping_.layout;
        const vk::ImageLayout dh_old = diff_hist_[cur_h].layout;
        const vk::ImageLayout sh_old = spec_hist_[cur_h].layout;
        const vk::ImageLayout gb_old = gbuf_hist_[cur_h].layout;

        scheduler_.Record([&](vk::CommandBuffer cmd) {
            const auto cs = vk::PipelineStageFlagBits2::eComputeShader;
            const auto wr = vk::AccessFlagBits2::eShaderStorageWrite;
            const auto rd = vk::AccessFlagBits2::eShaderSampledRead;
            const auto rw = vk::AccessFlagBits2::eShaderStorageRead | wr;

            cmd.fillBuffer(vk::Buffer{slot.stats_buf.handle}, 0u, 512u, 0u);
            if (fidx == 0u) {
                cmd.fillBuffer(vk::Buffer{gi_res_hist_.handle}, 0u, gi_res_hist_.size_bytes, 0u);
            }
            std::array<vk::ImageMemoryBarrier2, 5> ib0{};
            u32 n0 = 0u;
            ib0[n0++] = MakeImgBarrier(raw_spec_.img.image, rs_old, vk::ImageLayout::eGeneral, cs, wr);
            ib0[n0++] = MakeImgBarrier(gbuf_hist_[cur_h].img.image, gb_old, vk::ImageLayout::eGeneral, cs, wr);
            if (fidx == 0u) {
                ib0[n0++] = MakeImgBarrier(diff_hist_[prev_h].img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
                ib0[n0++] = MakeImgBarrier(spec_hist_[prev_h].img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
                ib0[n0++] = MakeImgBarrier(gbuf_hist_[prev_h].img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
            }
            const vk::MemoryBarrier2 mb0{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = cs,
                .dstAccessMask = rw | vk::AccessFlagBits2::eUniformRead | rd | vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            };
            cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb0, .imageMemoryBarrierCount = n0, .pImageMemoryBarriers = ib0.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *trace_pipe_);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *trace_pipe_layout_, 0u, 3u, tsets.data(), 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const auto ib1 = MakeImgBarrier(gbuf_hist_[cur_h].img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
            const std::array<vk::BufferMemoryBarrier2, 2> bb1{{
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = rw, .buffer = vk::Buffer{gi_res_work_.handle}, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = vk::Buffer{hg_keys.handle}, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmd.pipelineBarrier2({.bufferMemoryBarrierCount = 2u, .pBufferMemoryBarriers = bb1.data(), .imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &ib1});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *restir_temp_pipe_);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *restir_temp_pipe_layout_, 0u, 1u, &slot.restir_temp_set0, 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *spec_trace_pipe_);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *spec_trace_pipe_layout_, 0u, 3u, ssets.data(), 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 2> ib2{{
                MakeImgBarrier(raw_diff_.img.image, rd_old, vk::ImageLayout::eGeneral, cs, wr),
                MakeImgBarrier(raw_spec_.img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
            }};
            const std::array<vk::BufferMemoryBarrier2, 2> bb2{{
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = vk::Buffer{gi_res_work_.handle}, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .dstStageMask = cs, .dstAccessMask = wr, .buffer = vk::Buffer{gi_res_hist_.handle}, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmd.pipelineBarrier2({.bufferMemoryBarrierCount = 2u, .pBufferMemoryBarriers = bb2.data(), .imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = ib2.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *restir_spat_pipe_);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *restir_spat_pipe_layout_, 0u, 1u, &slot.restir_spat_set0, 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 3> ib3{{
                MakeImgBarrier(raw_diff_.img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(diff_hist_[cur_h].img.image, dh_old, vk::ImageLayout::eGeneral, cs, wr),
                MakeImgBarrier(spec_hist_[cur_h].img.image, sh_old, vk::ImageLayout::eGeneral, cs, wr),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 3u, .pImageMemoryBarriers = ib3.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *denoise_temp_pipe_);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *denoise_temp_pipe_layout_, 0u, 1u, &slot.denoise_temp_set0, 0u, nullptr);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 4> ib4{{
                MakeImgBarrier(diff_hist_[cur_h].img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(spec_hist_[cur_h].img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(diff_ping_.img.image, dp_old, vk::ImageLayout::eGeneral, cs, wr),
                MakeImgBarrier(spec_ping_.img.image, spg_old, vk::ImageLayout::eGeneral, cs, wr),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = ib4.data()});

            const RtPathTracerAtrousPush apc{1u, 0u, 1.2f, 0.9f};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *atrous_pipe_);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u, 1u, &slot.atrous_set0[0], 0u, nullptr);
            cmd.pushConstants(*atrous_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(apc), &apc);
            cmd.dispatch(gx, gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 2> to_src{{
                MakeImgBarrier(diff_ping_.img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead),
                MakeImgBarrier(spec_ping_.img.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead),
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = to_src.data()});
            const vk::BufferImageCopy bic{
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                .imageExtent = {half_w_, half_h_, 1u},
            };
            cmd.copyImageToBuffer(diff_ping_.img.image, vk::ImageLayout::eTransferSrcOptimal, vk::Buffer{rb_diff.handle}, 1u, &bic);
            cmd.copyImageToBuffer(spec_ping_.img.image, vk::ImageLayout::eTransferSrcOptimal, vk::Buffer{rb_spec.handle}, 1u, &bic);
        });
        scheduler_.Finish();

        raw_diff_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        raw_spec_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        diff_ping_.layout = vk::ImageLayout::eTransferSrcOptimal;
        spec_ping_.layout = vk::ImageLayout::eTransferSrcOptimal;
        diff_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        spec_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;

        RtPathTracerGpuCounters c{};
        std::memcpy(&c, slot.stats_buf.mapped, sizeof(c));
        u32 spec_c[8]{};
        std::memcpy(spec_c, static_cast<const u8*>(slot.stats_buf.mapped) + 256u, sizeof(spec_c));
        rep.diff_rays += c.diff_rays;
        rep.spec_rays += c.spec_rays + spec_c[0];
        rep.hash_hits += c.hash_hits + spec_c[1];
        rep.hash_writes += c.hash_writes;

        auto fp16_to_f32 = [](u16 h) -> float {
            const u32 s = (u32(h) & 0x8000u) << 16u;
            const u32 e = (u32(h) >> 10u) & 0x1Fu;
            const u32 m = u32(h) & 0x3FFu;
            u32 bits = 0u;
            if (e == 0u) {
                bits = s;
            } else if (e == 31u) {
                bits = s | 0x7F800000u | (m << 13u);
            } else {
                bits = s | ((e + 112u) << 23u) | (m << 13u);
            }
            float f = 0.0f;
            std::memcpy(&f, &bits, 4u);
            return f;
        };
        auto mean_center_luma = [&](const void* ptr) -> float {
            const auto* p = static_cast<const u16*>(ptr);
            double sum = 0.0;
            u32 cnt = 0u;
            for (u32 y = half_h_ / 4u; y < (half_h_ * 3u) / 4u; ++y) {
                for (u32 x = half_w_ / 4u; x < (half_w_ * 3u) / 4u; ++x) {
                    const u32 o = (y * half_w_ + x) * 4u;
                    const float r = fp16_to_f32(p[o + 0u]);
                    const float g = fp16_to_f32(p[o + 1u]);
                    const float b = fp16_to_f32(p[o + 2u]);
                    sum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
                    ++cnt;
                }
            }
            return (cnt > 0u) ? static_cast<float>(sum / double(cnt)) : 0.0f;
        };
        out_diff_luma = mean_center_luma(rb_diff.mapped);
        out_spec_luma = mean_center_luma(rb_spec.mapped);
    };

    float f1_spec = 0.0f;
    float f2_spec = 0.0f;
    run_frame(0u, rep.diff_bounce_luma, f1_spec);
    run_frame(1u, rep.frame2_diff_luma, f2_spec);
    rep.spec_mirror_luma = f2_spec;
    rep.vram_while_active_bytes = total_vram_bytes_;

    // Destroy test-only resources first, then verify ReleaseDisabledTargets reclaims 100% of pass targets
    tlas.reset();
    blas.reset();
    DestroyOwnedBufferNow(vb);
    DestroyOwnedBufferNow(ib);
    DestroyOwnedBufferNow(blas_buf);
    DestroyOwnedBufferNow(inst_buf);
    DestroyOwnedBufferNow(tlas_buf);
    DestroyOwnedBufferNow(scratch);
    DestroyOwnedBufferNow(meta_buf);
    DestroyOwnedBufferNow(lights_buf);
    DestroyOwnedBufferNow(hg_keys);
    DestroyOwnedBufferNow(hg_acc);
    DestroyOwnedBufferNow(hg_res);
    DestroyOwnedImageNow(dep_img);
    DestroyOwnedImageNow(nrm_img);
    DestroyOwnedImageNow(mat_img);
    DestroyOwnedImageNow(g0_img);
    DestroyOwnedBufferNow(rb_diff);
    DestroyOwnedBufferNow(rb_spec);

    ReleaseDisabledTargets(/*wait_idle=*/true);
    // Subtract static fallback resources so `vram_after_release_bytes` reflects strictly pass targets
    const u64 static_fb = fallback_mat_buf_.size_bytes + dummy_ssbo_.size_bytes +
                          dummy_rgba_img_.size_bytes;
    rep.vram_after_release_bytes =
        (total_vram_bytes_ > static_fb) ? (total_vram_bytes_ - static_fb) : 0u;

    if (rep.diff_rays < 1024u || rep.spec_rays < 1024u) {
        rep.failure_reason = "Insufficient traced rays";
        return rep;
    }
    if (rep.hash_writes == 0u) {
        rep.failure_reason = "Zero 360-deg Hash Grid feedback writes";
        return rep;
    }
    if (!(rep.diff_bounce_luma > 0.05f) || !(rep.spec_mirror_luma > 0.08f) ||
        !(rep.frame2_diff_luma > 0.05f)) {
        rep.failure_reason = "Bounce or specular reflection luma too low";
        return rep;
    }
    if (rep.vram_after_release_bytes != 0u) {
        rep.failure_reason = "Target VRAM leak after ReleaseDisabledTargets";
        return rep;
    }
    rep.passed = true;
    return rep;
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3B (v1.3.9-beta): Hardware Ray-Traced Reflections (`VK_KHR_ray_query` + Hybrid Hi-Z SSR).
#include "render/vk_rt_reflections.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>
#include <fmt/format.h>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/rt_refl_atrous_comp.h"
#include "bbgpu/shaders/rt_refl_composite_frag.h"
#include "bbgpu/shaders/rt_refl_debug_blit_frag.h"
#include "bbgpu/shaders/rt_refl_hiz_comp.h"
#include "bbgpu/shaders/rt_refl_prep_indirect_comp.h"
#include "bbgpu/shaders/rt_refl_rad_spd_comp.h"
#include "bbgpu/shaders/rt_refl_shade_comp.h"
#include "bbgpu/shaders/rt_refl_sky_capture_comp.h"
#include "bbgpu/shaders/rt_refl_ssr_comp.h"
#include "bbgpu/shaders/rt_refl_temporal_comp.h"
#include "bbgpu/shaders/rt_refl_trace_cutout_comp.h"
#include "bbgpu/shaders/rt_refl_trace_opaque_comp.h"
#include "common/logging/log.h"
#include "render/pipeline_cache.h"
#include "render/rt_accel_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

namespace {

std::mutex g_rt_refl_stats_mutex;
RtReflStatsSnapshot g_rt_refl_stats{};

void PublishRtReflStatsGlobal(const RtReflStatsSnapshot& s) noexcept {
    std::scoped_lock lk{g_rt_refl_stats_mutex};
    g_rt_refl_stats = s;
}

[[nodiscard]] u64 BytesPerPixel(vk::Format fmt) noexcept {
    static_assert(sizeof(VkAccelerationStructureInstanceKHR) == 64u);
    static_assert(offsetof(VkAccelerationStructureInstanceKHR, transform) == 0u);

    switch (fmt) {
    case vk::Format::eR8Uint:
    case vk::Format::eR8Unorm:
        return 1ULL;
    case vk::Format::eR8G8Unorm:
    case vk::Format::eR16Unorm:
    case vk::Format::eR16Sfloat:
        return 2ULL;
    case vk::Format::eB10G11R11UfloatPack32:
    case vk::Format::eR32Uint:
    case vk::Format::eR32Sfloat:
    case vk::Format::eR8G8B8A8Unorm:
        return 4ULL;
    case vk::Format::eR16G16B16A16Sfloat:
        return 8ULL;
    default:
        return 4ULL;
    }
}

void MultiplyAffine3x4(const std::array<float, 12>& a, const std::array<float, 12>& b,
                       float out[12]) noexcept {
    for (int r = 0; r < 3; ++r) {
        const float a0 = a[r * 4 + 0];
        const float a1 = a[r * 4 + 1];
        const float a2 = a[r * 4 + 2];
        const float a3 = a[r * 4 + 3];
        out[r * 4 + 0] = a0 * b[0] + a1 * b[4] + a2 * b[8];
        out[r * 4 + 1] = a0 * b[1] + a1 * b[5] + a2 * b[9];
        out[r * 4 + 2] = a0 * b[2] + a1 * b[6] + a2 * b[10];
        out[r * 4 + 3] = a0 * b[3] + a1 * b[7] + a2 * b[11] + a3;
    }
}

struct RtReflDiagEnv {
    int hybrid_override{-1};
    bool trace_enabled{true};
    bool temporal_enabled{true};
    bool atrous_enabled{true};
    bool full_res{false};
    bool cutout_opaque{false};
    bool pipeline_stats{false};
};

[[nodiscard]] const RtReflDiagEnv& GetRtReflDiagEnv() noexcept {
    static const RtReflDiagEnv env = [] {
        RtReflDiagEnv e{};
        e.hybrid_override = ParseRtReflTriStateEnv(std::getenv("BB_RT_REFL_HYBRID"));
        const int tr = ParseRtReflTriStateEnv(std::getenv("BB_RT_REFL_TRACE"));
        e.trace_enabled = (tr != 0);
        const int tp = ParseRtReflTriStateEnv(std::getenv("BB_RT_REFL_TEMPORAL"));
        e.temporal_enabled = (tp != 0);
        const int at = ParseRtReflTriStateEnv(std::getenv("BB_RT_REFL_ATROUS"));
        e.atrous_enabled = (at != 0);
        e.full_res = (ParseRtReflTriStateEnv(std::getenv("BB_RT_REFL_FULLRES")) == 1);
        e.cutout_opaque = (ParseRtReflTriStateEnv(std::getenv("BB_RT_CUTOUT_OPAQUE")) == 1);
        e.pipeline_stats = (ParseRtReflTriStateEnv(std::getenv("BB_RT_REFL_PIPELINE_STATS")) == 1);
        if (e.hybrid_override != -1 || !e.trace_enabled || !e.temporal_enabled ||
            !e.atrous_enabled || e.full_res || e.cutout_opaque || e.pipeline_stats) {
            std::printf("[RTRefl:DiagEnv] hybrid=%d trace=%d temp=%d atrous=%d full_res=%d "
                        "cutout_opaque=%d pipe_stats=%d\n",
                        e.hybrid_override, int(e.trace_enabled), int(e.temporal_enabled),
                        int(e.atrous_enabled), int(e.full_res), int(e.cutout_opaque),
                        int(e.pipeline_stats));
        }
        return e;
    }();
    return env;
}

} // namespace

VkRtReflectionsPass::VkRtReflectionsPass(const Instance& instance, Scheduler& scheduler,
                                         Runtime& runtime, VkRtAccelManager& rt_accel,
                                         BindlessRegistry* bindless, PipelineCache* pipeline_cache)
    : instance_{instance}, scheduler_{scheduler}, runtime_{runtime}, rt_accel_{rt_accel},
      bindless_{bindless}, pipeline_cache_{pipeline_cache} {
    hw_supported_ =
        instance_.IsRayTracingSupported() &&
        instance_.IsFormatSupported(vk::Format::eB10G11R11UfloatPack32,
                                    vk::FormatFeatureFlagBits2::eStorageImage |
                                        vk::FormatFeatureFlagBits2::eSampledImage);
    stats_.hw_supported = hw_supported_;
    PublishStats();
}

VkRtReflectionsPass::~VkRtReflectionsPass() {
    ReleaseDisabledTargets(/*wait_idle=*/true);
}

RtReflStatsSnapshot VkRtReflectionsPass::SnapshotStatsGlobal() noexcept {
    std::scoped_lock lk{g_rt_refl_stats_mutex};
    return g_rt_refl_stats;
}

void VkRtReflectionsPass::PublishStats() const noexcept {
    RtReflStatsSnapshot snap = stats_;
    snap.hw_supported = hw_supported_;
    snap.vram_bytes = total_vram_bytes_;
    PublishRtReflStatsGlobal(snap);
}

VkRtReflectionsPass::OwnedBuffer VkRtReflectionsPass::CreateOwnedBuffer(u64 size_bytes,
                                                                        vk::BufferUsageFlags usage,
                                                                        const char* debug_name,
                                                                        bool host_visible) {
    OwnedBuffer out{};
    const u64 sz = std::max<u64>(size_bytes, 64ULL);
    const VkBufferCreateInfo bci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sz,
        .usage = static_cast<VkBufferUsageFlags>(usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VmaAllocationCreateInfo aci{};
    aci.usage = host_visible ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    aci.flags = host_visible ? (VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                                VMA_ALLOCATION_CREATE_MAPPED_BIT)
                             : 0u;
    VmaAllocationInfo info{};
    const VkResult res =
        vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle, &out.alloc, &info);
    if (res != VK_SUCCESS || out.handle == VK_NULL_HANDLE) {
        return {};
    }
    out.size_bytes = sz;
    out.mapped = host_visible ? info.pMappedData : nullptr;
    if (host_visible) {
        VkMemoryPropertyFlags mem_props = 0;
        vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mem_props);
        out.is_coherent = (mem_props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    if (debug_name) {
        SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    }
    total_vram_bytes_ += sz;
    return out;
}

VkRtReflectionsPass::OwnedImage VkRtReflectionsPass::CreateOwnedImage(
    u32 width, u32 height, u32 mips, vk::Format fmt, const char* debug_name,
    vk::ImageUsageFlags extra_usage) {
    OwnedImage out{};
    const u32 safe_mips = std::clamp(mips, 1u, kPyramidMips);
    const vk::Device dev = instance_.GetDevice();
    out.img = VideoCore::HostImage(dev, instance_.GetAllocator());
    out.img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = fmt,
        .extent = {width, height, 1u},
        .mipLevels = safe_mips,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | extra_usage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    out.view = Check<"create RT refl image view">(dev.createImageViewUnique({
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, safe_mips, 0u, 1u},
    }));
    if (safe_mips > 1u) {
        for (u32 m = 0u; m < safe_mips; ++m) {
            out.mip_views[m] = Check<"create RT refl mip view">(dev.createImageViewUnique({
                .image = out.img.image,
                .viewType = vk::ImageViewType::e2D,
                .format = fmt,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, m, 1u, 0u, 1u},
            }));
        }
    }
    if (debug_name && out.img.image) {
        SetObjectName(dev, out.img.image, debug_name);
    }
    u64 px_total = 0ULL;
    u32 mw = width;
    u32 mh = height;
    for (u32 m = 0u; m < safe_mips; ++m) {
        px_total += static_cast<u64>(mw) * static_cast<u64>(mh);
        mw = (mw > 1u) ? (mw >> 1u) : 1u;
        mh = (mh > 1u) ? (mh >> 1u) : 1u;
    }
    out.layout = vk::ImageLayout::eUndefined;
    out.format = fmt;
    out.width = width;
    out.height = height;
    out.mip_levels = safe_mips;
    out.size_bytes = px_total * BytesPerPixel(fmt);
    total_vram_bytes_ += out.size_bytes;
    return out;
}

void VkRtReflectionsPass::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle != VK_NULL_HANDLE) {
        if (total_vram_bytes_ >= b.size_bytes) {
            total_vram_bytes_ -= b.size_bytes;
        } else {
            total_vram_bytes_ = 0u;
        }
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
    }
    b = {};
}

void VkRtReflectionsPass::DestroyOwnedImageNow(OwnedImage& im) noexcept {
    for (auto& mv : im.mip_views) {
        mv.reset();
    }
    im.view.reset();
    if (im.img.image) {
        if (total_vram_bytes_ >= im.size_bytes) {
            total_vram_bytes_ -= im.size_bytes;
        } else {
            total_vram_bytes_ = 0u;
        }
    }
    im.img = VideoCore::HostImage{};
    im.layout = vk::ImageLayout::eUndefined;
    im.size_bytes = 0u;
    im.width = 0u;
    im.height = 0u;
    im.mip_levels = 1u;
}

void VkRtReflectionsPass::RetireImageDeferred(u64 retire_tick, OwnedImage& im) {
    if (!im.img.image && !im.view) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.image = std::move(im);
    im = {};
    deferred_free_.push_back(std::move(item));
}

void VkRtReflectionsPass::RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b) {
    if (b.handle == VK_NULL_HANDLE) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.buffer = b;
    b = {};
    deferred_free_.push_back(std::move(item));
}

void VkRtReflectionsPass::DrainDeferredDeletions(bool force_all) {
    while (!deferred_free_.empty()) {
        auto& front = deferred_free_.front();
        if (!force_all && !scheduler_.IsFree(front.retire_tick)) {
            break;
        }
        DestroyOwnedImageNow(front.image);
        DestroyOwnedBufferNow(front.buffer);
        deferred_free_.pop_front();
    }
}

void VkRtReflectionsPass::BatchTransitionImages(vk::CommandBuffer cmdbuf,
                                                std::initializer_list<ImageTransitionSpec> specs) {
    std::array<vk::ImageMemoryBarrier2, 16> barriers{};
    u32 count = 0u;
    for (const auto& s : specs) {
        if (!s.image || !s.image->img.image) {
            continue;
        }
        if (s.image->layout == s.new_layout && s.new_layout != vk::ImageLayout::eGeneral) {
            continue;
        }
        vk::PipelineStageFlags2 src_stage = vk::PipelineStageFlagBits2::eTopOfPipe;
        vk::AccessFlags2 src_access = vk::AccessFlagBits2::eNone;
        if (s.image->layout == vk::ImageLayout::eGeneral) {
            src_stage = vk::PipelineStageFlagBits2::eComputeShader;
            src_access = vk::AccessFlagBits2::eShaderStorageWrite |
                         vk::AccessFlagBits2::eShaderStorageRead;
        } else if (s.image->layout == vk::ImageLayout::eShaderReadOnlyOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eFragmentShader;
            src_access = vk::AccessFlagBits2::eShaderSampledRead;
        } else if (s.image->layout == vk::ImageLayout::eTransferDstOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eTransfer;
            src_access = vk::AccessFlagBits2::eTransferWrite;
        } else if (s.image->layout == vk::ImageLayout::eTransferSrcOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eTransfer;
            src_access = vk::AccessFlagBits2::eTransferRead;
        }
        if (count >= barriers.size()) {
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = count,
                .pImageMemoryBarriers = barriers.data(),
            });
            count = 0u;
        }
        barriers[count++] = vk::ImageMemoryBarrier2{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = s.dst_stage,
            .dstAccessMask = s.dst_access,
            .oldLayout = s.image->layout,
            .newLayout = s.new_layout,
            .image = s.image->img.image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, s.image->mip_levels, 0u, 1u},
        };
        s.image->layout = s.new_layout;
    }
    if (count > 0u) {
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = count,
            .pImageMemoryBarriers = barriers.data(),
        });
    }
}

bool VkRtReflectionsPass::EnsureFallbackSet2() {
    const bool need_fb_set2 = (!bindless_ || !bindless_->IsAvailable());
    if (fallback_tex_view_ && dummy_ssbo_.handle != VK_NULL_HANDLE &&
        (!need_fb_set2 || fallback_set2_ != VK_NULL_HANDLE)) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    if (!fallback_tex_view_) {
        fallback_tex_img_ = VideoCore::HostImage(dev, instance_.GetAllocator());
        fallback_tex_img_.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .extent = {1u, 1u, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        total_vram_bytes_ += 4ULL;
        fallback_tex_view_ = Check<"create RT refl fallback tex view">(dev.createImageViewUnique({
            .image = fallback_tex_img_.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        }));
        fallback_sampler_ = Check<"create RT refl fallback sampler">(dev.createSamplerUnique({
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        }));
        const vk::Image fb_img = fallback_tex_img_.image;
        scheduler_.EndRendering();
        scheduler_.Record([fb_img](vk::CommandBuffer cmdbuf) {
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageMemoryBarrier2 to_dst{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eClear,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = fb_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_dst});
            const vk::ClearColorValue zero{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
            cmdbuf.clearColorImage(fb_img, vk::ImageLayout::eTransferDstOptimal, zero, rng);
            const vk::ImageMemoryBarrier2 to_ro{
                .srcStageMask = vk::PipelineStageFlagBits2::eClear,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = fb_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
        });
    }
    if (dummy_ssbo_.handle == VK_NULL_HANDLE) {
        dummy_ssbo_ =
            CreateOwnedBuffer(256ULL, vk::BufferUsageFlagBits::eStorageBuffer, "RTRefl:DummySSBO");
        if (!dummy_ssbo_.mapped) {
            return false;
        }
        std::memset(dummy_ssbo_.mapped, 0, dummy_ssbo_.size_bytes);
        if (!dummy_ssbo_.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), dummy_ssbo_.alloc, 0u,
                               dummy_ssbo_.size_bytes);
        }
    }
    if (fallback_set2_ == VK_NULL_HANDLE && (!bindless_ || !bindless_->IsAvailable())) {
        fallback_mat_buf_ = CreateOwnedBuffer(256ULL, vk::BufferUsageFlagBits::eStorageBuffer,
                                              "RTRefl:FallbackMat");
        if (!fallback_mat_buf_.mapped) {
            return false;
        }
        std::memset(fallback_mat_buf_.mapped, 0, fallback_mat_buf_.size_bytes);
        if (!fallback_mat_buf_.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), fallback_mat_buf_.alloc, 0u,
                               fallback_mat_buf_.size_bytes);
        }
        if (!fallback_set2_dsl_) {
            const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
                {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
                {1u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
                {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
            }};
            const std::array<vk::DescriptorBindingFlags, 3> bflags{{
                vk::DescriptorBindingFlagBits::ePartiallyBound,
                vk::DescriptorBindingFlagBits::ePartiallyBound,
                vk::DescriptorBindingFlags{},
            }};
            const vk::DescriptorSetLayoutBindingFlagsCreateInfo bf_ci{
                .bindingCount = u32(bflags.size()),
                .pBindingFlags = bflags.data(),
            };
            fallback_set2_dsl_ =
                Check<"create RT refl fallback Set 2 DSL">(dev.createDescriptorSetLayoutUnique({
                    .pNext = &bf_ci,
                    .bindingCount = u32(bindings.size()),
                    .pBindings = bindings.data(),
                }));
        }
        const std::array<vk::DescriptorPoolSize, 3> psizes{{
            {vk::DescriptorType::eSampledImage, 1u},
            {vk::DescriptorType::eSampler, 1u},
            {vk::DescriptorType::eStorageBuffer, 1u},
        }};
        fallback_set2_pool_ =
            Check<"create RT refl fallback Set 2 pool">(dev.createDescriptorPoolUnique({
                .maxSets = 1u,
                .poolSizeCount = u32(psizes.size()),
                .pPoolSizes = psizes.data(),
            }));
        const vk::DescriptorSetLayout dsl_h = *fallback_set2_dsl_;
        auto sets = Check<"alloc RT refl fallback Set 2">(dev.allocateDescriptorSets({
            .descriptorPool = *fallback_set2_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &dsl_h,
        }));
        fallback_set2_ = sets[0];

        const vk::DescriptorImageInfo img_info{VK_NULL_HANDLE, *fallback_tex_view_,
                                               vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo smp_info{*fallback_sampler_, VK_NULL_HANDLE,
                                               vk::ImageLayout::eUndefined};
        const vk::DescriptorBufferInfo mat_info{vk::Buffer{fallback_mat_buf_.handle}, 0u,
                                                VK_WHOLE_SIZE};
        const std::array<vk::WriteDescriptorSet, 3> writes{{
            {.dstSet = fallback_set2_, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_info},
            {.dstSet = fallback_set2_, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &smp_info},
            {.dstSet = fallback_set2_, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &mat_info},
        }};
        dev.updateDescriptorSets(writes, {});
    }
    return true;
}

bool VkRtReflectionsPass::EnsureInitialized() {
    if (initialized_) {
        return true;
    }
    if (init_failed_ || !hw_supported_) {
        return false;
    }
    if (!EnsureFallbackSet2() || !EnsurePipelines()) {
        init_failed_ = true;
        return false;
    }

    const vk::Device dev = instance_.GetDevice();
    samp_point_ = Check<"create RT refl point sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 16.0f,
    }));
    samp_linear_ = Check<"create RT refl linear sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 16.0f,
    }));

    // Descriptor pool sized generously for `kFramesInFlight` x 11 Wavefront sets + 1 empty Set 1.
    const std::array<vk::DescriptorPoolSize, 6> psizes{{
        {vk::DescriptorType::eAccelerationStructureKHR, kFramesInFlight * 4u},
        {vk::DescriptorType::eUniformBuffer, kFramesInFlight * 8u},
        {vk::DescriptorType::eStorageBuffer, kFramesInFlight * 32u},
        {vk::DescriptorType::eSampledImage, kFramesInFlight * 80u},
        {vk::DescriptorType::eStorageImage, kFramesInFlight * 28u},
        {vk::DescriptorType::eSampler, kFramesInFlight * 24u},
    }};
    desc_pool_ = Check<"create RT refl desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kFramesInFlight * 12u + 4u,
        .poolSizeCount = u32(psizes.size()),
        .pPoolSizes = psizes.data(),
    }));

    const vk::DescriptorSetLayout empty_dsl_h = *empty_set1_dsl_;
    empty_set1_ = Check<"alloc RT refl empty Set 1">(dev.allocateDescriptorSets({
        .descriptorPool = *desc_pool_,
        .descriptorSetCount = 1u,
        .pSetLayouts = &empty_dsl_h,
    }))[0];

    const std::array<vk::DescriptorSetLayout, 11> per_frame_dsls{{
        *hiz_set0_dsl_,
        *rad_set0_dsl_,
        *prep_set0_dsl_,
        *ssr_set0_dsl_,
        *trace_set0_dsl_,
        *shade_set0_dsl_,
        *temporal_set0_dsl_,
        *atrous_set0_dsl_,
        *comp_set0_dsl_,
        *debug_set0_dsl_,
        *sky_cap_set0_dsl_,
    }};
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        auto& slot = ring_[i];
        slot.trace_ubo = CreateOwnedBuffer(sizeof(RtReflTraceUbo),
                                           vk::BufferUsageFlagBits::eUniformBuffer,
                                           "RTRefl:TraceUBO");
        slot.denoise_ubo = CreateOwnedBuffer(sizeof(RtReflDenoiseUbo),
                                             vk::BufferUsageFlagBits::eUniformBuffer,
                                             "RTRefl:DenoiseUBO");
        slot.stats_buf = CreateOwnedBuffer(sizeof(RtReflGpuCounters),
                                           vk::BufferUsageFlagBits::eStorageBuffer |
                                               vk::BufferUsageFlagBits::eTransferDst,
                                           "RTRefl:StatsBuf");
        if (!slot.trace_ubo.mapped || !slot.denoise_ubo.mapped || !slot.stats_buf.mapped) {
            init_failed_ = true;
            return false;
        }
        std::memset(slot.stats_buf.mapped, 0, sizeof(RtReflGpuCounters));
        auto sets = Check<"alloc RT refl frame sets">(dev.allocateDescriptorSets({
            .descriptorPool = *desc_pool_,
            .descriptorSetCount = u32(per_frame_dsls.size()),
            .pSetLayouts = per_frame_dsls.data(),
        }));
        slot.hiz_set0 = sets[0];
        slot.rad_set0 = sets[1];
        slot.prep_set0 = sets[2];
        slot.ssr_set0 = sets[3];
        slot.trace_set0 = sets[4];
        slot.shade_set0 = sets[5];
        slot.temporal_set0 = sets[6];
        slot.atrous_set0 = sets[7];
        slot.comp_set0 = sets[8];
        slot.debug_set0 = sets[9];
        slot.sky_cap_set0 = sets[10];

        if (instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod > 0.0f) {
            slot.timing_pool = Check<"create RT refl timing pool">(dev.createQueryPoolUnique({
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = kQueriesPerFrame,
            }));
        }
    }

    initialized_ = true;
    return true;
}

bool VkRtReflectionsPass::EnsurePipelines() {
    if (pipes_ready_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());

    empty_set1_dsl_ =
        Check<"create RT refl empty Set 1 DSL">(dev.createDescriptorSetLayoutUnique({}));

    // 1. Hi-Z + Tile Classifier + Wavefront Compaction DSL (12 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 12> hiz_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    hiz_set0_dsl_ = Check<"create RT refl hiz DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(hiz_b.size()),
        .pBindings = hiz_b.data(),
    }));

    // 2. Pre-VFX Radiance SPD DSL (6 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 6> rad_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    rad_set0_dsl_ = Check<"create RT refl rad DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(rad_b.size()),
        .pBindings = rad_b.data(),
    }));

    // 2b. Wavefront Indirect Prep DSL (1 binding)
    const vk::DescriptorSetLayoutBinding prep_b{
        0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute};
    prep_set0_dsl_ = Check<"create RT refl prep DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = 1u,
        .pBindings = &prep_b,
    }));

    // 2c. Dedicated Medium Hybrid Hi-Z SSR DSL (16 bindings: +15 full-res pre-VFX HDR for mirrors)
    const std::array<vk::DescriptorSetLayoutBinding, 16> ssr_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {13u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {14u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {15u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    ssr_set0_dsl_ = Check<"create RT refl ssr DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(ssr_b.size()),
        .pBindings = ssr_b.data(),
    }));

    // 3. Wavefront Primary RT Tracer Set 0 DSL (23 bindings: +22 full-res pre-VFX HDR for mirrors)
    const std::array<vk::DescriptorSetLayoutBinding, 23> trace_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {13u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {14u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {15u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {16u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {17u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {18u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {19u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {20u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {21u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {22u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    trace_set0_dsl_ = Check<"create RT refl trace DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(trace_b.size()),
        .pBindings = trace_b.data(),
    }));

    // 3b. Wavefront Off-Screen Material Shader Set 0 DSL (18 bindings, Set 0 -> Set 1 -> Set 2)
    const std::array<vk::DescriptorSetLayoutBinding, 18> shade_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {13u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {14u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {15u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {16u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {17u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    shade_set0_dsl_ = Check<"create RT refl shade DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(shade_b.size()),
        .pBindings = shade_b.data(),
    }));

    // 4. Temporal Accumulation Set 0 DSL (15 bindings — `hist_len` packed inside `gbuf_hist_` + `tex_spec` + `tex_obj_motion`)
    const std::array<vk::DescriptorSetLayoutBinding, 15> temp_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {13u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {14u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    temporal_set0_dsl_ = Check<"create RT refl temporal DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(temp_b.size()),
        .pBindings = temp_b.data(),
    }));

    // 5. Roughness-Adaptive A-Trous Set 0 DSL (9 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 9> at_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    atrous_set0_dsl_ = Check<"create RT refl atrous DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(at_b.size()),
        .pBindings = at_b.data(),
    }));

    // 6. Energy-Conserving PBR Composite Set 0 DSL (13 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 13> comp_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {7u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {8u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {9u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {10u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {12u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
    }};
    comp_set0_dsl_ = Check<"create RT refl comp DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(comp_b.size()),
        .pBindings = comp_b.data(),
    }));

    // 7. Debug Blit Set 0 DSL (6 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 6> dbg_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {4u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {5u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
    }};
    debug_set0_dsl_ = Check<"create RT refl debug DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(dbg_b.size()),
        .pBindings = dbg_b.data(),
    }));

    // 8. Post-Skybox Moon & Sky Capture Set 0 DSL (7 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 7> sky_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    sky_cap_set0_dsl_ = Check<"create RT refl sky cap DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(sky_b.size()),
        .pBindings = sky_b.data(),
    }));

    // Pipeline layouts
    const vk::PushConstantRange pre_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                        sizeof(RtReflPrePush)};
    const vk::DescriptorSetLayout hiz_dsl = *hiz_set0_dsl_;
    hiz_pipe_layout_ = Check<"create RT refl hiz PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &hiz_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pre_pcr,
    }));
    const vk::DescriptorSetLayout rad_dsl = *rad_set0_dsl_;
    rad_pipe_layout_ = Check<"create RT refl rad PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &rad_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pre_pcr,
    }));

    const vk::PushConstantRange prep_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                         sizeof(RtReflPrepPush)};
    const vk::DescriptorSetLayout prep_dsl = *prep_set0_dsl_;
    prep_pipe_layout_ = Check<"create RT refl prep PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &prep_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &prep_pcr,
    }));
    const vk::DescriptorSetLayout ssr_dsl = *ssr_set0_dsl_;
    ssr_pipe_layout_ = Check<"create RT refl ssr PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &ssr_dsl,
    }));

    const vk::DescriptorSetLayout set2_dsl =
        has_bindless ? bindless_->SetLayout() : *fallback_set2_dsl_;
    const std::array<vk::DescriptorSetLayout, 3> trace_dsls{
        *trace_set0_dsl_,
        *empty_set1_dsl_,
        set2_dsl,
    };
    trace_pipe_layout_ = Check<"create RT refl trace PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(trace_dsls.size()),
        .pSetLayouts = trace_dsls.data(),
    }));

    const std::array<vk::DescriptorSetLayout, 3> shade_dsls{
        *shade_set0_dsl_,
        *empty_set1_dsl_,
        set2_dsl,
    };
    shade_pipe_layout_ = Check<"create RT refl shade PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(shade_dsls.size()),
        .pSetLayouts = shade_dsls.data(),
    }));

    const vk::DescriptorSetLayout temp_dsl = *temporal_set0_dsl_;
    temporal_pipe_layout_ = Check<"create RT refl temporal PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &temp_dsl,
    }));
    const vk::DescriptorSetLayout at_dsl = *atrous_set0_dsl_;
    atrous_pipe_layout_ = Check<"create RT refl atrous PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &at_dsl,
    }));

    const vk::PushConstantRange comp_pcr{vk::ShaderStageFlagBits::eFragment, 0u,
                                         sizeof(RtReflCompPush)};
    const vk::DescriptorSetLayout comp_dsl = *comp_set0_dsl_;
    comp_pipe_layout_ = Check<"create RT refl comp PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &comp_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &comp_pcr,
    }));

    const vk::PushConstantRange dbg_pcr{vk::ShaderStageFlagBits::eFragment, 0u,
                                        sizeof(RtReflDebugPush)};
    const vk::DescriptorSetLayout dbg_dsl = *debug_set0_dsl_;
    debug_pipe_layout_ = Check<"create RT refl debug PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &dbg_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &dbg_pcr,
    }));

    const vk::PushConstantRange sky_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                        sizeof(RtReflSkyPush)};
    const vk::DescriptorSetLayout sky_dsl = *sky_cap_set0_dsl_;
    sky_cap_pipe_layout_ = Check<"create RT refl sky cap PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &sky_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &sky_pcr,
    }));

    const bool capture_pipe_stats =
        GetRtReflDiagEnv().pipeline_stats && instance_.IsPipelineExecutablePropertiesSupported();

    auto log_pipe_stats = [&](vk::Pipeline pipe, const char* name) {
        if (!capture_pipe_stats || !pipe) {
            return;
        }
        const auto execs = dev.getPipelineExecutablePropertiesKHR({.pipeline = pipe});
        if (execs.result != vk::Result::eSuccess) {
            return;
        }
        for (u32 ei = 0u; ei < execs.value.size(); ++ei) {
            const auto stats = dev.getPipelineExecutableStatisticsKHR(
                {.pipeline = pipe, .executableIndex = ei});
            if (stats.result != vk::Result::eSuccess) {
                continue;
            }
            std::string line = "[RTRefl:PipeStats] ";
            line += name;
            line += " [";
            line += execs.value[ei].name.data();
            line += "]:";
            for (const auto& st : stats.value) {
                line += " ";
                line += st.name.data();
                line += "=";
                switch (st.format) {
                case vk::PipelineExecutableStatisticFormatKHR::eBool32:
                    line += st.value.b32 ? "1" : "0";
                    break;
                case vk::PipelineExecutableStatisticFormatKHR::eInt64:
                    line += std::to_string(st.value.i64);
                    break;
                case vk::PipelineExecutableStatisticFormatKHR::eUint64:
                    line += std::to_string(st.value.u64);
                    break;
                case vk::PipelineExecutableStatisticFormatKHR::eFloat64: {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "%.2f", st.value.f64);
                    line += buf;
                    break;
                }
                }
            }
            std::printf("%s\n", line.c_str());
        }
    };

    const u32 omm_spec_val = instance_.IsOpacityMicromapSupported() ? 1u : 0u;
    const vk::SpecializationMapEntry omm_spec_entry{
        .constantID = 7u,
        .offset = 0u,
        .size = sizeof(u32),
    };
    const vk::SpecializationInfo omm_spec_info{
        .mapEntryCount = 1u,
        .pMapEntries = &omm_spec_entry,
        .dataSize = sizeof(u32),
        .pData = &omm_spec_val,
    };

    auto make_cs = [&](std::span<const u32> spv, vk::PipelineLayout layout,
                       const char* name,
                       const vk::SpecializationInfo* spec = nullptr) -> vk::UniquePipeline {
        vk::UniqueShaderModule mod(CompileSPV(spv, dev), dev);
        auto res = dev.createComputePipelineUnique(
            {},
            {
                .flags = capture_pipe_stats
                             ? vk::PipelineCreateFlagBits::eCaptureStatisticsKHR
                             : vk::PipelineCreateFlags{},
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = *mod,
                          .pName = "main",
                          .pSpecializationInfo = spec},
                .layout = layout,
            });
        if (res.result != vk::Result::eSuccess) {
            return {};
        }
        SetObjectName(dev, *res.value, name);
        log_pipe_stats(*res.value, name);
        if (pipeline_cache_) {
            pipeline_cache_->NoteExternalPipelineCompiled();
        }
        return std::move(res.value);
    };

    hiz_pipe_ = make_cs(RT_REFL_HIZ_COMP, *hiz_pipe_layout_, "RTRefl:HiZ");
    rad_pipe_ = make_cs(RT_REFL_RAD_SPD_COMP, *rad_pipe_layout_, "RTRefl:RadSPD");
    prep_pipe_ = make_cs(RT_REFL_PREP_INDIRECT_COMP, *prep_pipe_layout_, "RTRefl:PrepInd");
    ssr_pipe_ = make_cs(RT_REFL_SSR_COMP, *ssr_pipe_layout_, "RTRefl:SSR");
    trace_opaque_pipe_ =
        make_cs(RT_REFL_TRACE_OPAQUE_COMP, *trace_pipe_layout_, "RTRefl:TraceOpaque");
    trace_cutout_pipe_ = make_cs(RT_REFL_TRACE_CUTOUT_COMP, *trace_pipe_layout_,
                                 "RTRefl:TraceCutout", &omm_spec_info);
    shade_pipe_ =
        make_cs(RT_REFL_SHADE_COMP, *shade_pipe_layout_, "RTRefl:ShadeOff", &omm_spec_info);
    temporal_pipe_ = make_cs(RT_REFL_TEMPORAL_COMP, *temporal_pipe_layout_, "RTRefl:Temporal");
    atrous_pipe_ = make_cs(RT_REFL_ATROUS_COMP, *atrous_pipe_layout_, "RTRefl:ATrous");
    sky_cap_pipe_ = make_cs(RT_REFL_SKY_CAPTURE_COMP, *sky_cap_pipe_layout_, "RTRefl:SkyCap");

    comp_vs_ = vk::UniqueShaderModule(CompileSPV(FULLSCREEN_VERT, dev), dev);
    comp_fs_ = vk::UniqueShaderModule(CompileSPV(RT_REFL_COMPOSITE_FRAG, dev), dev);
    debug_fs_ = vk::UniqueShaderModule(CompileSPV(RT_REFL_DEBUG_BLIT_FRAG, dev), dev);

    if (!hiz_pipe_ || !rad_pipe_ || !prep_pipe_ || !ssr_pipe_ || !trace_opaque_pipe_ ||
        !trace_cutout_pipe_ || !shade_pipe_ || !temporal_pipe_ || !atrous_pipe_ ||
        !sky_cap_pipe_ || !comp_vs_ || !comp_fs_ || !debug_fs_) {
        return false;
    }

    pipes_ready_ = true;
    return true;
}

vk::Pipeline VkRtReflectionsPass::GetOrCreateCompositePipeline(vk::Format color_format) {
    if (const auto it = comp_pipes_.find(color_format); it != comp_pipes_.end()) {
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
    // Energy-conserving signed FP16 additive delta blend (`dst_rgb += src_rgb`, preserve `dst_a`).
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
    auto pipe = Check<"create RT refl composite pipeline">(dev.createGraphicsPipelineUnique(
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
    SetObjectName(dev, handle, "RTRefl:Composite");
    comp_pipes_.emplace(color_format, std::move(pipe));
    return handle;
}

vk::Pipeline VkRtReflectionsPass::GetOrCreateDebugPipeline(vk::Format color_format) {
    if (const auto it = debug_pipes_.find(color_format); it != debug_pipes_.end()) {
        return *it->second;
    }
    const vk::Device dev = instance_.GetDevice();
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex, .module = *comp_vs_, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment, .module = *debug_fs_, .pName = "main"},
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
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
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
    auto pipe = Check<"create RT refl debug pipeline">(dev.createGraphicsPipelineUnique(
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
            .layout = *debug_pipe_layout_,
        }));
    const vk::Pipeline handle = *pipe;
    SetObjectName(dev, handle, "RTRefl:DebugBlit");
    debug_pipes_.emplace(color_format, std::move(pipe));
    return handle;
}

bool VkRtReflectionsPass::EnsureTargets(u32 width, u32 height) {
    if (width < 16u || height < 16u) {
        return false;
    }
    if (alloc_w_ == width && alloc_h_ == height && refl_raw_.view) {
        return true;
    }
    const u64 retire = scheduler_.CurrentTick();
    RetireImageDeferred(retire, hiz_pyramid_);
    RetireImageDeferred(retire, rad_pyramid_);
    RetireImageDeferred(retire, prev_sky_hdr_);
    RetireImageDeferred(retire, tile_mask_);
    RetireImageDeferred(retire, refl_raw_);
    RetireImageDeferred(retire, refl_raw_aux_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire, refl_hist_[i]);
        RetireImageDeferred(retire, gbuf_hist_[i]);
    }
    RetireBufferDeferred(retire, active_tile_list_);
    RetireBufferDeferred(retire, rt_ray_list_);
    RetireBufferDeferred(retire, off_hits_);
    RetireBufferDeferred(retire, indirect_ctrl_);

    const u32 half_w = std::max((width + 1u) >> 1u, 1u);
    const u32 half_h = std::max((height + 1u) >> 1u, 1u);
    const u32 sky_w = std::max((width + 3u) >> 2u, 1u);
    const u32 sky_h = std::max((height + 3u) >> 2u, 1u);
    const u32 tw = std::max((width + 15u) >> 4u, 1u);
    const u32 th = std::max((height + 15u) >> 4u, 1u);
    const u32 ray_cap = ComputeRtReflRayListCap(width, height);
    const u32 off_cap = ComputeRtReflOffHitCap(width, height);

    hiz_pyramid_ = CreateOwnedImage(half_w, half_h, kPyramidMips, vk::Format::eR16Unorm,
                                    "RTRefl:HiZPyramid");
    rad_pyramid_ = CreateOwnedImage(half_w, half_h, kPyramidMips,
                                    vk::Format::eB10G11R11UfloatPack32, "RTRefl:RadPyramid");
    prev_sky_hdr_ = CreateOwnedImage(sky_w, sky_h, kSkyMips,
                                     vk::Format::eB10G11R11UfloatPack32, "RTRefl:PrevSkyHdr");
    tile_mask_ = CreateOwnedImage(tw, th, 1u, vk::Format::eR8Uint, "RTRefl:TileMask");
    refl_raw_ = CreateOwnedImage(width, height, 1u, vk::Format::eB10G11R11UfloatPack32,
                                 "RTRefl:RawAndFinal", vk::ImageUsageFlagBits::eTransferSrc);
    refl_raw_aux_ = CreateOwnedImage(half_w, height, 1u, vk::Format::eR8Uint, "RTRefl:RawAuxHalf");
    for (u32 i = 0u; i < 2u; ++i) {
        refl_hist_[i] = CreateOwnedImage(
            width, height, 1u, vk::Format::eR16G16B16A16Sfloat,
            i == 0u ? "RTRefl:Hist0" : "RTRefl:Hist1", vk::ImageUsageFlagBits::eTransferSrc);
        gbuf_hist_[i] = CreateOwnedImage(width, height, 1u, vk::Format::eR32Uint,
                                         i == 0u ? "RTRefl:GbufLen0" : "RTRefl:GbufLen1");
    }

    active_tile_list_ = CreateOwnedBuffer(u64(tw) * u64(th) * sizeof(u32),
                                          vk::BufferUsageFlagBits::eStorageBuffer,
                                          "RTRefl:ActiveTileList", /*host_visible=*/false);
    rt_ray_list_ = CreateOwnedBuffer(u64(ray_cap) * sizeof(u32),
                                     vk::BufferUsageFlagBits::eStorageBuffer, "RTRefl:RayList",
                                     /*host_visible=*/false);
    off_hits_ = CreateOwnedBuffer(u64(off_cap) * sizeof(RtReflOffHitRecord),
                                  vk::BufferUsageFlagBits::eStorageBuffer, "RTRefl:OffHits",
                                  /*host_visible=*/false);
    indirect_ctrl_ = CreateOwnedBuffer(256ULL,
                                       vk::BufferUsageFlagBits::eStorageBuffer |
                                           vk::BufferUsageFlagBits::eIndirectBuffer |
                                           vk::BufferUsageFlagBits::eTransferDst,
                                       "RTRefl:IndirectCtrl", /*host_visible=*/false);
    if (!active_tile_list_.handle || !rt_ray_list_.handle || !off_hits_.handle ||
        !indirect_ctrl_.handle) {
        return false;
    }

    alloc_w_ = width;
    alloc_h_ = height;
    tile_w_ = tw;
    tile_h_ = th;
    ray_list_cap_ = ray_cap;
    off_hit_cap_ = off_cap;
    targets_primed_ = false;
    has_prev_cam_ = false;
    prev_sky_valid_ = false;
    sky_cam_ = {};
    hist_slot_ = 0u;
    for (auto& s : ring_) {
        s.static_desc_written = false;
    }
    return true;
}

void VkRtReflectionsPass::OnFrameStart() noexcept {
    ran_this_frame_ = false;
    // NOTE (M2): `frame_idx_` and `hist_slot_` advance strictly inside `Execute()` right when a
    // frame actually renders reflections, so skipped/menu frames never desync `hist_slot_` from `prev_cam_`!
}

void VkRtReflectionsPass::PollCompletedTimings() {
    const float period_ns =
        instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod;
    const vk::Device dev = instance_.GetDevice();
    for (auto& slot : ring_) {
        if (!slot.timing_pending || slot.last_used_tick == 0u) {
            continue;
        }
        if (!scheduler_.IsFree(slot.last_used_tick)) {
            continue;
        }
        slot.timing_pending = false;

        // Read back workgroup-reduced atomic ray stats asynchronously (zero stall!).
        if (slot.stats_buf.mapped) {
            if (!slot.stats_buf.is_coherent) {
                vmaInvalidateAllocation(instance_.GetAllocator(), slot.stats_buf.alloc, 0u,
                                        sizeof(RtReflGpuCounters));
            }
            RtReflGpuCounters cnt{};
            std::memcpy(&cnt, slot.stats_buf.mapped, sizeof(cnt));
            stats_.glossy_samples = cnt.glossy_samples;
            stats_.ssr_hits = cnt.ssr_hits;
            stats_.rt_rays = cnt.rt_rays;
            stats_.rt_screen_reuse = cnt.rt_screen_reuse;
            stats_.rt_offscreen_hits = cnt.rt_offscreen_hits;
            stats_.sky_misses = cnt.sky_misses;
            stats_.rt_fallback_pct =
                (cnt.glossy_samples > 0u)
                    ? (100.0f * static_cast<float>(cnt.rt_rays) /
                       static_cast<float>(cnt.glossy_samples))
                    : 0.0f;
        }

        if (period_ns > 0.0f && slot.timing_pool) {
            std::array<u64, kQueriesPerFrame> ts{};
            const vk::Result r = dev.getQueryPoolResults(
                *slot.timing_pool, 0u, kQueriesPerFrame, ts.size() * sizeof(u64), ts.data(),
                sizeof(u64), vk::QueryResultFlagBits::e64);
            if (r == vk::Result::eSuccess) {
                auto dt_ms = [&](u32 a, u32 b) -> float {
                    if (ts[b] <= ts[a]) {
                        return 0.0f;
                    }
                    return static_cast<float>(static_cast<double>(ts[b] - ts[a]) *
                                              static_cast<double>(period_ns) * 1e-6);
                };
                const float p = dt_ms(0u, 1u);
                const float ssr = slot.hybrid_ssr ? dt_ms(2u, 3u) : 0.0f;
                const float op = dt_ms(4u, 5u);
                const float cu = dt_ms(6u, 7u);
                const float sh = dt_ms(8u, 9u);
                const float tr = ssr + op + cu + sh;
                const float tp = dt_ms(10u, 11u);
                const float at = dt_ms(12u, 13u);
                const float cp = dt_ms(14u, 15u);
                const bool smooth = (stats_.total_ms > 0.001f && stats_.hybrid_ssr == slot.hybrid_ssr);
                const float a = smooth ? 0.15f : 1.0f;
                const float b = 1.0f - a;
                stats_.pre_ms = stats_.pre_ms * b + p * a;
                stats_.ssr_ms = stats_.ssr_ms * b + ssr * a;
                stats_.trace_opaque_ms = stats_.trace_opaque_ms * b + op * a;
                stats_.trace_cutout_ms = stats_.trace_cutout_ms * b + cu * a;
                stats_.shade_off_ms = stats_.shade_off_ms * b + sh * a;
                stats_.trace_ms = stats_.trace_ms * b + tr * a;
                stats_.temporal_ms = stats_.temporal_ms * b + tp * a;
                stats_.atrous_ms = stats_.atrous_ms * b + at * a;
                stats_.composite_ms = stats_.composite_ms * b + cp * a;
                stats_.total_ms = stats_.pre_ms + stats_.trace_ms + stats_.temporal_ms +
                                  stats_.atrous_ms + stats_.composite_ms;
            }
        }
        stats_.hybrid_ssr = slot.hybrid_ssr;
        PublishStats();
    }
}

void VkRtReflectionsPass::ProcessFrameMaintenance() {
    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();

    const int mode = BbSettings::EffectiveRtReflectionsMode();
    if (mode <= 0 || !hw_supported_) {
        if (initialized_ || alloc_w_ > 0u || total_vram_bytes_ > 0u) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        }
        stats_.active = false;
        stats_.mode = 0u;
        stats_.debug_mode = 0u;
        stats_.pre_ms = 0.0f;
        stats_.ssr_ms = 0.0f;
        stats_.trace_opaque_ms = 0.0f;
        stats_.trace_cutout_ms = 0.0f;
        stats_.shade_off_ms = 0.0f;
        stats_.trace_ms = 0.0f;
        stats_.temporal_ms = 0.0f;
        stats_.atrous_ms = 0.0f;
        stats_.composite_ms = 0.0f;
        stats_.total_ms = 0.0f;
        stats_.cpu_ms = 0.0f;
        stats_.glossy_samples = 0u;
        stats_.ssr_hits = 0u;
        stats_.rt_rays = 0u;
        stats_.rt_screen_reuse = 0u;
        stats_.rt_offscreen_hits = 0u;
        stats_.sky_misses = 0u;
        stats_.rt_fallback_pct = 0.0f;
        PublishStats();
    }
}

void VkRtReflectionsPass::ReleaseDisabledTargets(bool wait_idle) {
    const u64 retire = scheduler_.CurrentTick();
    if (wait_idle) {
        scheduler_.Finish();
        (void)instance_.GetDevice().waitIdle();
    }
    RetireImageDeferred(retire, hiz_pyramid_);
    RetireImageDeferred(retire, rad_pyramid_);
    RetireImageDeferred(retire, prev_sky_hdr_);
    RetireImageDeferred(retire, tile_mask_);
    RetireImageDeferred(retire, refl_raw_);
    RetireImageDeferred(retire, refl_raw_aux_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire, refl_hist_[i]);
        RetireImageDeferred(retire, gbuf_hist_[i]);
    }
    RetireBufferDeferred(retire, active_tile_list_);
    RetireBufferDeferred(retire, rt_ray_list_);
    RetireBufferDeferred(retire, off_hits_);
    RetireBufferDeferred(retire, indirect_ctrl_);
    for (auto& slot : ring_) {
        RetireBufferDeferred(retire, slot.trace_ubo);
        RetireBufferDeferred(retire, slot.denoise_ubo);
        RetireBufferDeferred(retire, slot.stats_buf);
        slot.hiz_set0 = VK_NULL_HANDLE;
        slot.rad_set0 = VK_NULL_HANDLE;
        slot.prep_set0 = VK_NULL_HANDLE;
        slot.ssr_set0 = VK_NULL_HANDLE;
        slot.trace_set0 = VK_NULL_HANDLE;
        slot.shade_set0 = VK_NULL_HANDLE;
        slot.temporal_set0 = VK_NULL_HANDLE;
        slot.atrous_set0 = VK_NULL_HANDLE;
        slot.comp_set0 = VK_NULL_HANDLE;
        slot.debug_set0 = VK_NULL_HANDLE;
        slot.sky_cap_set0 = VK_NULL_HANDLE;
        slot.timing_pending = false;
        slot.last_used_tick = 0u;
        if (wait_idle) {
            slot.timing_pool.reset();
        } else if (slot.timing_pool) {
            const vk::Device dev = instance_.GetDevice();
            const vk::QueryPool qp = slot.timing_pool.release();
            scheduler_.DeferOperation([dev, qp] { dev.destroyQueryPool(qp); });
        }
    }
    RetireBufferDeferred(retire, fallback_mat_buf_);
    RetireBufferDeferred(retire, dummy_ssbo_);
    if (fallback_tex_img_.image || fallback_tex_view_) {
        OwnedImage fb_wrap{};
        fb_wrap.img = std::move(fallback_tex_img_);
        fb_wrap.view = std::move(fallback_tex_view_);
        fb_wrap.size_bytes = 4ULL;
        fallback_tex_img_ = VideoCore::HostImage{};
        RetireImageDeferred(retire, fb_wrap);
    }

    auto destroy_handles = [&] {
        fallback_sampler_.reset();
        fallback_set2_pool_.reset();
        fallback_set2_dsl_.reset();
        fallback_set2_ = VK_NULL_HANDLE;
        desc_pool_.reset();
        empty_set1_ = VK_NULL_HANDLE;
        samp_point_.reset();
        samp_linear_.reset();
        comp_pipes_.clear();
        debug_pipes_.clear();
        hiz_pipe_.reset();
        rad_pipe_.reset();
        prep_pipe_.reset();
        ssr_pipe_.reset();
        trace_opaque_pipe_.reset();
        trace_cutout_pipe_.reset();
        shade_pipe_.reset();
        temporal_pipe_.reset();
        atrous_pipe_.reset();
        sky_cap_pipe_.reset();
        comp_vs_.reset();
        comp_fs_.reset();
        debug_fs_.reset();
    };
    if (wait_idle) {
        destroy_handles();
        DrainDeferredDeletions(/*force_all=*/true);
    } else {
        const vk::Device dev = instance_.GetDevice();
        if (desc_pool_) {
            const vk::DescriptorPool p = desc_pool_.release();
            scheduler_.DeferOperation([dev, p] { dev.destroyDescriptorPool(p); });
        }
        empty_set1_ = VK_NULL_HANDLE;
        if (fallback_set2_pool_) {
            const vk::DescriptorPool p = fallback_set2_pool_.release();
            scheduler_.DeferOperation([dev, p] { dev.destroyDescriptorPool(p); });
        }
        fallback_set2_ = VK_NULL_HANDLE;
        if (samp_point_) {
            const vk::Sampler s = samp_point_.release();
            scheduler_.DeferOperation([dev, s] { dev.destroySampler(s); });
        }
        if (samp_linear_) {
            const vk::Sampler s = samp_linear_.release();
            scheduler_.DeferOperation([dev, s] { dev.destroySampler(s); });
        }
        if (fallback_sampler_) {
            const vk::Sampler s = fallback_sampler_.release();
            scheduler_.DeferOperation([dev, s] { dev.destroySampler(s); });
        }
        DrainDeferredDeletions(/*force_all=*/false);
    }
    initialized_ = false;
    for (auto& s : ring_) {
        s.static_desc_written = false;
    }
    if (wait_idle) {
        pipes_ready_ = false;
    }
    alloc_w_ = 0u;
    alloc_h_ = 0u;
    tile_w_ = 0u;
    tile_h_ = 0u;
    ray_list_cap_ = 0u;
    off_hit_cap_ = 0u;
    targets_primed_ = false;
    has_prev_cam_ = false;
    prev_sky_valid_ = false;
    sky_cam_ = {};
    ran_this_frame_ = false;
    PublishStats();
}

vk::ImageView VkRtReflectionsPass::FinalReflView() const noexcept {
    return (ran_this_frame_ && refl_raw_.view) ? *refl_raw_.view : vk::ImageView{};
}

vk::ImageView VkRtReflectionsPass::SpecularHitDistView() const noexcept {
    const u32 cur_h = hist_slot_ & 1u;
    return (ran_this_frame_ && refl_hist_[cur_h].view) ? *refl_hist_[cur_h].view
                                                       : vk::ImageView{};
}

bool VkRtReflectionsPass::ComputeHistoryValid(const CameraMotion::SsrCameraSnapshot& cam, u32 width,
                                              u32 height, float out_reproject[12],
                                              float& out_cam_speed) noexcept {
    out_cam_speed = 0.0f;
    if (!cam.valid || !has_prev_cam_ || !prev_cam_.valid || !targets_primed_ || width == 0u ||
        height == 0u) {
        return false;
    }
    const float dx = cam.inv_view[3] - prev_cam_.inv_view[3];
    const float dy = cam.inv_view[7] - prev_cam_.inv_view[7];
    const float dz = cam.inv_view[11] - prev_cam_.inv_view[11];
    const float pos_delta = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float fwd_dot = cam.inv_view[2] * prev_cam_.inv_view[2] +
                          cam.inv_view[6] * prev_cam_.inv_view[6] +
                          cam.inv_view[10] * prev_cam_.inv_view[10];
    const float proj_diff = std::max(std::abs(cam.proj[0] - prev_cam_.proj[0]),
                                     std::abs(cam.proj[1] - prev_cam_.proj[1]));
    if (!std::isfinite(pos_delta) || !std::isfinite(fwd_dot) || pos_delta >= 4.0f ||
        fwd_dot <= 0.70f || proj_diff >= 0.25f) {
        return false;
    }
    MultiplyAffine3x4(prev_cam_.view, cam.inv_view, out_reproject);
    out_cam_speed =
        std::clamp(pos_delta * 2.5f + (1.0f - std::clamp(fwd_dot, 0.0f, 1.0f)) * 25.0f, 0.0f, 1.0f);
    return true;
}

bool VkRtReflectionsPass::Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                                  const RtReflectionsFrameInputs& in, int mode,
                                  vk::Image proxy_img, u32 proxy_w, u32 proxy_h) {
    if (mode <= 0 || !hw_supported_ || !in.ssr.valid || !in.cam.valid) {
        return false;
    }
    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 64u && proxy_h >= 64u);
    const u32 w = use_proxy ? proxy_w : hdr_image.info.size.width;
    const u32 h = use_proxy ? proxy_h : hdr_image.info.size.height;
    if (w < 64u || h < 64u || !hdr_view || !in.ssr.depth_view || !in.ssr.gloss_view ||
        !in.ssr.normal_view || !in.ssr.spec_view || !in.ssr.ao_view || !in.ssr.env_view ||
        !in.ssr.ssbo1_info.buffer || !in.ssr.ssbo2_info.buffer) {
        return false;
    }
    if (!EnsureInitialized() || !EnsureTargets(w, h)) {
        return false;
    }

    // Ensure TLAS & RtInstanceMeta[] are built for this frame (idempotent if RT Shadows already built it).
    if (!rt_accel_.BuildFrame(in.cam)) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    const vk::Buffer inst_buf = rt_accel_.ActiveInstancesBuffer();
    if (!tlas || !meta_buf || !inst_buf) {
        return false;
    }

    const vk::Pipeline comp_pipe = GetOrCreateCompositePipeline(hdr_image.info.pixel_format);
    if (!comp_pipe) {
        return false;
    }

    const auto cpu_t0 = std::chrono::steady_clock::now();
    const auto& diag = GetRtReflDiagEnv();
    const RtReflectionsMode rmode =
        (mode >= 3) ? RtReflectionsMode::High
                    : ((mode == 2) ? RtReflectionsMode::Medium : RtReflectionsMode::Low);
    const bool hybrid_ssr = ResolveRtReflHybridEnabled(rmode, diag.hybrid_override);
    const bool full_res = diag.full_res;

    const u32 ring_idx = ring_cursor_++ % kFramesInFlight;
    auto& slot = ring_[ring_idx];
    if (slot.last_used_tick != 0u && !scheduler_.IsFree(slot.last_used_tick)) {
        scheduler_.Wait(slot.last_used_tick);
        PollCompletedTimings();
    }

    // Advance `frame_idx_` and `hist_slot_` strictly on executed frames so `prev_h` always matches `prev_cam_`!
    ++frame_idx_;
    hist_slot_ ^= 1u;
    const u32 cur_h = hist_slot_ & 1u;
    const u32 prev_h = cur_h ^ 1u;

    // Populate Trace UBO
    RtReflTraceUbo tubo{};
    std::memcpy(tubo.cur_inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(tubo.cur_inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(tubo.cur_inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(tubo.cur_view_row0, &in.cam.view[0], 16u);
    std::memcpy(tubo.cur_view_row1, &in.cam.view[4], 16u);
    std::memcpy(tubo.cur_view_row2, &in.cam.view[8], 16u);
    std::memcpy(tubo.cur_proj, in.cam.proj.data(), 16u);
    tubo.cur_jitter_inv_dims[0] = in.cam.jitter[0] / float(w);
    tubo.cur_jitter_inv_dims[1] = in.cam.jitter[1] / float(h);
    tubo.cur_jitter_inv_dims[2] = 1.0f / float(w);
    tubo.cur_jitter_inv_dims[3] = 1.0f / float(h);
    tubo.dims[0] = w;
    tubo.dims[1] = h;
    tubo.dims[2] = tile_w_;
    tubo.dims[3] = tile_h_;

    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    const vk::Buffer lights_buf =
        (in.clustered_lights && in.clustered_lights->ActiveLightsBuffer())
            ? in.clustered_lights->ActiveLightsBuffer()
            : vk::Buffer{dummy_ssbo_.handle};
    const u32 light_count =
        (in.clustered_lights && in.clustered_lights->ActiveLightsBuffer())
            ? in.clustered_lights->ActiveLightCount()
            : 0u;

    u32 trace_flags = 0u;
    if (hybrid_ssr) {
        trace_flags |= kRtReflTraceFlagHybridSsr;
    }
    if (has_bindless) {
        trace_flags |= kRtReflTraceFlagHasBindless;
    }
    if (in.dir_valid && in.dir_ssbo_info.buffer) {
        trace_flags |= kRtReflTraceFlagHasDirLight;
    }
    if (in.fog_valid && in.fog_ssbo_info.buffer) {
        trace_flags |= kRtReflTraceFlagHasFogCb;
    }
    if (light_count > 0u) {
        trace_flags |= kRtReflTraceFlagHasClusterLights;
    }
    if (!diag.trace_enabled) {
        trace_flags |= kRtReflTraceFlagSkipRayQuery;
    }
    if (full_res) {
        trace_flags |= kRtReflTraceFlagFullRes;
    }
    if (rmode == RtReflectionsMode::High) {
        trace_flags |= kRtReflTraceFlagMoonShadowRay;
    }
    const bool effective_cutout_opaque = diag.cutout_opaque || (rmode == RtReflectionsMode::Low);
    if (effective_cutout_opaque) {
        trace_flags |= kRtReflTraceFlagCutoutOpaque;
    }
    const bool use_prev_sky = prev_sky_valid_ && sky_cam_.valid;
    if (use_prev_sky) {
        trace_flags |= kRtReflTraceFlagHasPrevSky;
    }

    tubo.params0[0] = trace_flags;
    tubo.params0[1] = frame_idx_;
    tubo.params0[2] = light_count;
    tubo.params0[3] = in.dir_d0_dword_offset;
    tubo.params1[0] = in.fog_d0_dword_offset;
    tubo.params1[1] = kPyramidMips - 1u;
    tubo.params1[2] = kPyramidMips - 1u;
    tubo.params1[3] = (rmode == RtReflectionsMode::High)
                          ? 48u
                          : ((rmode == RtReflectionsMode::Medium) ? 32u : 20u);
    const float gloss_min =
        (rmode == RtReflectionsMode::High)
            ? kRtReflDefaultGlossMin
            : ((rmode == RtReflectionsMode::Medium) ? kRtReflMediumGlossMin : kRtReflLowGlossMin);
    tubo.tunings[0] = (rmode == RtReflectionsMode::High)
                          ? 14.0f
                          : ((rmode == RtReflectionsMode::Medium) ? 8.0f : 6.0f);
    tubo.tunings[1] = (rmode == RtReflectionsMode::High)
                          ? 128.0f
                          : ((rmode == RtReflectionsMode::Medium) ? 96.0f : 64.0f);
    tubo.tunings[2] = (rmode == RtReflectionsMode::High)
                          ? 30.0f
                          : ((rmode == RtReflectionsMode::Medium) ? 24.0f : 16.0f);
    tubo.tunings[3] = gloss_min;
    const auto& sky_ref = use_prev_sky ? sky_cam_ : in.cam;
    std::memcpy(tubo.prev_view_row0, &sky_ref.view[0], 16u);
    std::memcpy(tubo.prev_view_row1, &sky_ref.view[4], 16u);
    std::memcpy(tubo.prev_view_row2, &sky_ref.view[8], 16u);
    std::memcpy(tubo.prev_proj, sky_ref.proj.data(), 16u);
    const float cutout_gloss =
        (rmode == RtReflectionsMode::High) ? kRtReflCutoutGlossHigh : kRtReflCutoutGlossMedium;
    const bool quarter_all = (rmode == RtReflectionsMode::Low && !full_res);
    const bool quarter_rough = (rmode == RtReflectionsMode::Medium && !full_res);
    const float rough_split_gloss = quarter_rough ? kRtReflMediumRoughSplitGloss : 0.0f;
    tubo.wf_caps[0] = ray_list_cap_;
    tubo.wf_caps[1] = off_hit_cap_;
    std::memcpy(&tubo.wf_caps[2], &cutout_gloss, sizeof(float));
    std::memcpy(&tubo.wf_caps[3], &rough_split_gloss, sizeof(float));
    std::memcpy(slot.trace_ubo.mapped, &tubo, sizeof(tubo));
    if (!slot.trace_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.trace_ubo.alloc, 0u, sizeof(tubo));
    }

    // Populate Denoise UBO (Parallax-Correct Virtual Reprojection + 16-bit FP16 Temporal + A-Trous)
    RtReflDenoiseUbo dubo{};
    float reproj[12]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    float cam_speed = 0.0f;
    const bool hist_valid =
        diag.temporal_enabled && ComputeHistoryValid(in.cam, w, h, reproj, cam_speed);
    std::memcpy(dubo.reproject_row0, &reproj[0], 16u);
    std::memcpy(dubo.reproject_row1, &reproj[4], 16u);
    std::memcpy(dubo.reproject_row2, &reproj[8], 16u);
    std::memcpy(dubo.cur_proj, in.cam.proj.data(), 16u);
    std::memcpy(dubo.prev_proj, hist_valid ? prev_cam_.proj.data() : in.cam.proj.data(), 16u);
    dubo.jitter_params[0] = in.cam.jitter[0] / float(w);
    dubo.jitter_params[1] = in.cam.jitter[1] / float(h);
    dubo.jitter_params[2] = hist_valid ? (prev_cam_.jitter[0] / float(w)) : dubo.jitter_params[0];
    dubo.jitter_params[3] = hist_valid ? (prev_cam_.jitter[1] / float(h)) : dubo.jitter_params[1];
    dubo.dims[0] = w;
    dubo.dims[1] = h;
    dubo.dims[2] = tile_w_;
    dubo.dims[3] = tile_h_;
    u32 dflags = kRtReflDenoiseFlagParallaxReproj;
    if (hist_valid) {
        dflags |= kRtReflDenoiseFlagHistValid;
    }
    if (full_res) {
        dflags |= kRtReflDenoiseFlagFullRes;
    }
    if (quarter_rough) {
        dflags |= kRtReflDenoiseFlagQuarterRough;
    }
    if (quarter_all) {
        dflags |= kRtReflDenoiseFlagQuarterAll;
    }
    if (!diag.atrous_enabled) {
        dflags |= kRtReflDenoiseFlagSkipAtrous;
    }
    if (in.obj_motion_view) {
        dflags |= kRtReflDenoiseFlagHasObjMotion;
    }
    const float max_hist = (rmode == RtReflectionsMode::High)
                               ? 24.0f
                               : ((rmode == RtReflectionsMode::Medium) ? 22.0f : 26.0f);
    const u32 rough_split_u8 =
        static_cast<u32>(std::clamp(std::lround(rough_split_gloss * 255.0f), 0l, 255l));
    dubo.ctrl[0] = dflags;
    dubo.ctrl[1] = (frame_idx_ & 3u) | (rough_split_u8 << 8u);
    std::memcpy(&dubo.ctrl[2], &cam_speed, sizeof(float));
    std::memcpy(&dubo.ctrl[3], &max_hist, sizeof(float));
    dubo.atrous[0] = 0.85f;  // phi_luma (Reinhard-compressed space)
    dubo.atrous[1] = 20.0f;  // phi_normal max (mirrors; rough wet stone scales down to 3.0)
    dubo.atrous[2] = 0.08f;  // phi_depth
    dubo.atrous[3] = 10.0f;  // phi_gloss
    dubo.inv_dims[0] = 1.0f / float(w);
    dubo.inv_dims[1] = 1.0f / float(h);
    dubo.inv_dims[2] = gloss_min;
    dubo.inv_dims[3] = 1.0f / float(std::max((w + 1u) >> 1u, 1u));
    std::memcpy(slot.denoise_ubo.mapped, &dubo, sizeof(dubo));
    if (!slot.denoise_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.denoise_ubo.alloc, 0u, sizeof(dubo));
    }

    prev_cam_ = in.cam;
    has_prev_cam_ = true;

    // Update all per-pass descriptors on the idle ring slot before recording commands.
    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, in.ssr.depth_view, in.ssr.depth_layout};
    const vk::DescriptorImageInfo gls_ii{VK_NULL_HANDLE, in.ssr.gloss_view, in.ssr.gloss_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.ssr.normal_view, in.ssr.normal_layout};
    const vk::DescriptorImageInfo spc_ii{VK_NULL_HANDLE, in.ssr.spec_view, in.ssr.spec_layout};
    const vk::DescriptorImageInfo ao_ii{VK_NULL_HANDLE, in.ssr.ao_view, in.ssr.ao_layout};
    const vk::DescriptorImageInfo env_ii{VK_NULL_HANDLE, in.ssr.env_view, in.ssr.env_layout};
    const vk::DescriptorImageInfo g0_ii{
        VK_NULL_HANDLE,
        in.g0_view ? in.g0_view : *fallback_tex_view_,
        in.g0_view ? in.g0_layout : vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    const vk::DescriptorImageInfo hdr_ro{VK_NULL_HANDLE, hdr_view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo hiz_all{VK_NULL_HANDLE, *hiz_pyramid_.view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rad_all{VK_NULL_HANDLE, *rad_pyramid_.view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rad_m0{VK_NULL_HANDLE, *rad_pyramid_.mip_views[0],
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sky_ro{VK_NULL_HANDLE, *prev_sky_hdr_.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo tmask_g{VK_NULL_HANDLE, *tile_mask_.view,
                                          vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo tmask_r{VK_NULL_HANDLE, *tile_mask_.view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo raw_g{VK_NULL_HANDLE, *refl_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo raw_r{VK_NULL_HANDLE, *refl_raw_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo aux_g{VK_NULL_HANDLE, *refl_raw_aux_.view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo aux_r{VK_NULL_HANDLE, *refl_raw_aux_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo hist_cg{VK_NULL_HANDLE, *refl_hist_[cur_h].view,
                                          vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo hist_cr{VK_NULL_HANDLE, *refl_hist_[cur_h].view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo hist_pr{VK_NULL_HANDLE, *refl_hist_[prev_h].view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gb_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};

    std::array<vk::DescriptorImageInfo, kPyramidMips> hiz_m{};
    std::array<vk::DescriptorImageInfo, kPyramidMips> rad_m{};
    for (u32 m = 0u; m < kPyramidMips; ++m) {
        hiz_m[m] = {VK_NULL_HANDLE, *hiz_pyramid_.mip_views[m], vk::ImageLayout::eGeneral};
        rad_m[m] = {VK_NULL_HANDLE, *rad_pyramid_.mip_views[m], vk::ImageLayout::eGeneral};
    }

    const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo inst_bi{inst_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.trace_ubo.handle}, 0u, sizeof(tubo)};
    const vk::DescriptorBufferInfo dubo_bi{vk::Buffer{slot.denoise_ubo.handle}, 0u, sizeof(dubo)};
    const vk::DescriptorBufferInfo lights_bi{lights_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo dir_bi =
        (in.dir_valid && in.dir_ssbo_info.buffer)
            ? in.dir_ssbo_info
            : vk::DescriptorBufferInfo{vk::Buffer{dummy_ssbo_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo fog_bi =
        (in.fog_valid && in.fog_ssbo_info.buffer)
            ? in.fog_ssbo_info
            : vk::DescriptorBufferInfo{vk::Buffer{dummy_ssbo_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo stats_bi{vk::Buffer{slot.stats_buf.handle}, 0u,
                                            sizeof(RtReflGpuCounters)};
    const vk::DescriptorBufferInfo ctrl_bi{vk::Buffer{indirect_ctrl_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo tlist_bi{vk::Buffer{active_tile_list_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo rlist_bi{vk::Buffer{rt_ray_list_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo ohits_bi{vk::Buffer{off_hits_.handle}, 0u, VK_WHOLE_SIZE};

    // Batch descriptor writes; cache static internal bindings per ring slot (`static_desc_written`)
    // to cut per-frame `vkUpdateDescriptorSets` CPU overhead by ~60%!
    const bool write_static = !slot.static_desc_written;
    slot.static_desc_written = true;
    std::array<vk::WriteDescriptorSet, 120> writes{};
    u32 wn = 0u;
    auto push_img = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                        const vk::DescriptorImageInfo* ii) {
        writes[wn++] = {
            .dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
    };
    auto push_buf = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                        const vk::DescriptorBufferInfo* bi) {
        writes[wn++] = {
            .dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
    };

    // Hi-Z + Compaction (3 dynamic, 9 static)
    push_img(slot.hiz_set0, 0u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.hiz_set0, 1u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.hiz_set0, 11u, vk::DescriptorType::eSampledImage, &spc_ii);
    if (write_static) {
        push_img(slot.hiz_set0, 2u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(slot.hiz_set0, 3u, vk::DescriptorType::eStorageImage, &hiz_m[0]);
        push_img(slot.hiz_set0, 4u, vk::DescriptorType::eStorageImage, &hiz_m[1]);
        push_img(slot.hiz_set0, 5u, vk::DescriptorType::eStorageImage, &hiz_m[2]);
        push_img(slot.hiz_set0, 6u, vk::DescriptorType::eStorageImage, &hiz_m[3]);
        push_img(slot.hiz_set0, 7u, vk::DescriptorType::eStorageImage, &tmask_g);
        push_buf(slot.hiz_set0, 8u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        push_buf(slot.hiz_set0, 9u, vk::DescriptorType::eStorageBuffer, &tlist_bi);
        push_buf(slot.hiz_set0, 10u, vk::DescriptorType::eStorageBuffer, &rlist_bi);
    }

    // Rad SPD (1 dynamic, 5 static)
    push_img(slot.rad_set0, 0u, vk::DescriptorType::eSampledImage, &hdr_ro);
    if (write_static) {
        push_img(slot.rad_set0, 1u, vk::DescriptorType::eSampler, &sl_ii);
        push_img(slot.rad_set0, 2u, vk::DescriptorType::eStorageImage, &rad_m[0]);
        push_img(slot.rad_set0, 3u, vk::DescriptorType::eStorageImage, &rad_m[1]);
        push_img(slot.rad_set0, 4u, vk::DescriptorType::eStorageImage, &rad_m[2]);
        push_img(slot.rad_set0, 5u, vk::DescriptorType::eStorageImage, &rad_m[3]);
    }

    // Prep Indirect (1 static)
    if (write_static) {
        push_buf(slot.prep_set0, 0u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
    }

    // Dedicated Medium Hybrid SSR (5 dynamic, 11 static; binding 15 = full-res pre-VFX HDR!)
    push_img(slot.ssr_set0, 1u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.ssr_set0, 4u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.ssr_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_buf(slot.ssr_set0, 8u, vk::DescriptorType::eStorageBuffer, &lights_bi);
    push_img(slot.ssr_set0, 15u, vk::DescriptorType::eSampledImage, &hdr_ro);
    if (write_static) {
        push_buf(slot.ssr_set0, 0u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        push_img(slot.ssr_set0, 2u, vk::DescriptorType::eSampledImage, &hiz_all);
        push_img(slot.ssr_set0, 3u, vk::DescriptorType::eSampledImage, &rad_all);
        push_img(slot.ssr_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(slot.ssr_set0, 7u, vk::DescriptorType::eSampler, &sl_ii);
        push_buf(slot.ssr_set0, 9u, vk::DescriptorType::eStorageBuffer, &tlist_bi);
        push_buf(slot.ssr_set0, 10u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        push_buf(slot.ssr_set0, 11u, vk::DescriptorType::eStorageBuffer, &rlist_bi);
        push_img(slot.ssr_set0, 12u, vk::DescriptorType::eStorageImage, &raw_g);
        push_img(slot.ssr_set0, 13u, vk::DescriptorType::eStorageImage, &aux_g);
        push_buf(slot.ssr_set0, 14u, vk::DescriptorType::eStorageBuffer, &stats_bi);
    }

    // Wavefront Primary Trace (12 dynamic, 11 static; binding 22 = full-res pre-VFX HDR!)
    writes[wn++] = {
        .pNext = &as_w,
        .dstSet = slot.trace_set0,
        .dstBinding = 0u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
    };
    push_buf(slot.trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    push_img(slot.trace_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.trace_set0, 5u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.trace_set0, 6u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_img(slot.trace_set0, 7u, vk::DescriptorType::eSampledImage, &spc_ii);
    push_img(slot.trace_set0, 8u, vk::DescriptorType::eSampledImage, &env_ii);
    push_img(slot.trace_set0, 9u, vk::DescriptorType::eSampledImage, &g0_ii);
    push_buf(slot.trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &lights_bi);
    push_buf(slot.trace_set0, 14u, vk::DescriptorType::eStorageBuffer, &dir_bi);
    push_buf(slot.trace_set0, 15u, vk::DescriptorType::eStorageBuffer, &fog_bi);
    push_img(slot.trace_set0, 22u, vk::DescriptorType::eSampledImage, &hdr_ro);
    if (write_static) {
        push_buf(slot.trace_set0, 2u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        push_img(slot.trace_set0, 4u, vk::DescriptorType::eSampledImage, &rad_all);
        push_img(slot.trace_set0, 10u, vk::DescriptorType::eSampledImage, &sky_ro);
        push_img(slot.trace_set0, 11u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(slot.trace_set0, 12u, vk::DescriptorType::eSampler, &sl_ii);
        push_img(slot.trace_set0, 16u, vk::DescriptorType::eStorageImage, &raw_g);
        push_img(slot.trace_set0, 17u, vk::DescriptorType::eStorageImage, &aux_g);
        push_buf(slot.trace_set0, 18u, vk::DescriptorType::eStorageBuffer, &stats_bi);
        push_buf(slot.trace_set0, 19u, vk::DescriptorType::eStorageBuffer, &rlist_bi);
        push_buf(slot.trace_set0, 20u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        push_buf(slot.trace_set0, 21u, vk::DescriptorType::eStorageBuffer, &ohits_bi);
    }

    // Wavefront Compacted Off-Screen Shade (12 dynamic, 6 static)
    writes[wn++] = {
        .pNext = &as_w,
        .dstSet = slot.shade_set0,
        .dstBinding = 0u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
    };
    push_buf(slot.shade_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    push_buf(slot.shade_set0, 2u, vk::DescriptorType::eStorageBuffer, &inst_bi);
    push_img(slot.shade_set0, 4u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.shade_set0, 5u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.shade_set0, 6u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_img(slot.shade_set0, 7u, vk::DescriptorType::eSampledImage, &spc_ii);
    push_img(slot.shade_set0, 8u, vk::DescriptorType::eSampledImage, &env_ii);
    push_img(slot.shade_set0, 9u, vk::DescriptorType::eSampledImage, &g0_ii);
    push_buf(slot.shade_set0, 11u, vk::DescriptorType::eStorageBuffer, &lights_bi);
    push_buf(slot.shade_set0, 12u, vk::DescriptorType::eStorageBuffer, &dir_bi);
    push_buf(slot.shade_set0, 13u, vk::DescriptorType::eStorageBuffer, &fog_bi);
    if (write_static) {
        push_buf(slot.shade_set0, 3u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        push_img(slot.shade_set0, 10u, vk::DescriptorType::eSampler, &sp_ii);
        push_buf(slot.shade_set0, 14u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        push_buf(slot.shade_set0, 15u, vk::DescriptorType::eStorageBuffer, &ohits_bi);
        push_img(slot.shade_set0, 16u, vk::DescriptorType::eStorageImage, &raw_g);
        push_img(slot.shade_set0, 17u, vk::DescriptorType::eStorageImage, &aux_g);
    }

    // Temporal (8 dynamic, 6 static)
    push_img(slot.temporal_set0, 3u, vk::DescriptorType::eSampledImage, &hist_pr);
    push_img(slot.temporal_set0, 4u, vk::DescriptorType::eSampledImage, &gb_pr);
    push_img(slot.temporal_set0, 5u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.temporal_set0, 6u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.temporal_set0, 7u, vk::DescriptorType::eSampledImage, &nrm_ii);
    const vk::DescriptorImageInfo refl_obj_mv_ii =
        in.obj_motion_view
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.obj_motion_view, in.obj_motion_layout}
            : gb_pr;
    push_img(slot.temporal_set0, 11u, vk::DescriptorType::eStorageImage, &hist_cg);
    push_img(slot.temporal_set0, 12u, vk::DescriptorType::eStorageImage, &gb_cg);
    push_img(slot.temporal_set0, 13u, vk::DescriptorType::eSampledImage, &spc_ii);
    push_img(slot.temporal_set0, 14u, vk::DescriptorType::eSampledImage, &refl_obj_mv_ii);
    if (write_static) {
        push_buf(slot.temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
        push_img(slot.temporal_set0, 1u, vk::DescriptorType::eSampledImage, &raw_r);
        push_img(slot.temporal_set0, 2u, vk::DescriptorType::eSampledImage, &aux_r);
        push_img(slot.temporal_set0, 8u, vk::DescriptorType::eSampledImage, &tmask_r);
        push_img(slot.temporal_set0, 9u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(slot.temporal_set0, 10u, vk::DescriptorType::eSampler, &sl_ii);
    }

    // A-Trous (5 dynamic, 4 static)
    push_img(slot.atrous_set0, 1u, vk::DescriptorType::eSampledImage, &hist_cr);
    push_img(slot.atrous_set0, 2u, vk::DescriptorType::eSampledImage, &gb_cr);
    push_img(slot.atrous_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.atrous_set0, 4u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.atrous_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_ii);
    if (write_static) {
        push_buf(slot.atrous_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
        push_img(slot.atrous_set0, 6u, vk::DescriptorType::eSampledImage, &tmask_r);
        push_img(slot.atrous_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(slot.atrous_set0, 8u, vk::DescriptorType::eStorageImage, &raw_g);
    }

    // Composite (8 dynamic, 5 static)
    push_img(slot.comp_set0, 1u, vk::DescriptorType::eSampledImage, &dep_ii);
    push_img(slot.comp_set0, 2u, vk::DescriptorType::eSampledImage, &gls_ii);
    push_img(slot.comp_set0, 3u, vk::DescriptorType::eSampledImage, &nrm_ii);
    push_img(slot.comp_set0, 4u, vk::DescriptorType::eSampledImage, &spc_ii);
    push_img(slot.comp_set0, 5u, vk::DescriptorType::eSampledImage, &ao_ii);
    push_img(slot.comp_set0, 6u, vk::DescriptorType::eSampledImage, &env_ii);
    push_buf(slot.comp_set0, 11u, vk::DescriptorType::eStorageBuffer, &in.ssr.ssbo1_info);
    push_buf(slot.comp_set0, 12u, vk::DescriptorType::eStorageBuffer, &in.ssr.ssbo2_info);
    if (write_static) {
        push_img(slot.comp_set0, 0u, vk::DescriptorType::eSampledImage, &raw_r);
        push_img(slot.comp_set0, 7u, vk::DescriptorType::eSampledImage, &rad_m0);
        push_img(slot.comp_set0, 8u, vk::DescriptorType::eSampledImage, &tmask_r);
        push_img(slot.comp_set0, 9u, vk::DescriptorType::eSampler, &sp_ii);
        push_img(slot.comp_set0, 10u, vk::DescriptorType::eSampler, &sl_ii);
    }

    dev.updateDescriptorSets(wn, writes.data(), 0u, nullptr);

    scheduler_.EndRendering();

    // Transition main HDR target -> ShaderReadOnly for Pre-VFX Radiance SPD.
    if (!use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                         vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderSampledRead);
        runtime_.FlushBarriers();
    }

    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Ssr_HiZAndMips);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x3B003B01ULL, w, h, static_cast<u32>(mode)),
                   [w, h, hybrid_ssr, quarter_all, quarter_rough] {
                       return fmt::format("RT Reflections ({}) {}x{} [VK_KHR_ray_query]",
                                          hybrid_ssr ? "Hybrid SSR+RT"
                                                     : (quarter_all
                                                            ? "Low 0.25x RT"
                                                            : (quarter_rough ? "Adaptive RT"
                                                                             : "Full RT")),
                                          w, h);
                   });
    }

    const vk::QueryPool qpool = slot.timing_pool ? *slot.timing_pool : vk::QueryPool{};
    const bool need_prime = !targets_primed_;
    targets_primed_ = true;

    const vk::DescriptorSet set2_ds = has_bindless ? bindless_->DescriptorSet() : fallback_set2_;
    const std::array<vk::DescriptorSet, 3> trace_sets{slot.trace_set0, empty_set1_, set2_ds};
    const std::array<vk::DescriptorSet, 3> shade_sets{slot.shade_set0, empty_set1_, set2_ds};

    u32 pre_flags = 0u;
    if (full_res) {
        pre_flags |= kRtReflPreFlagFullRes;
    }
    if (hybrid_ssr) {
        pre_flags |= kRtReflPreFlagHybridSsr;
    }
    if (effective_cutout_opaque) {
        pre_flags |= kRtReflPreFlagCutoutOpaque;
    }
    if (quarter_rough) {
        pre_flags |= kRtReflPreFlagQuarterRough;
    }
    if (quarter_all) {
        pre_flags |= kRtReflPreFlagQuarterAll;
    }
    const RtReflPrePush pre_pc{
        w,
        h,
        hiz_pyramid_.width,
        hiz_pyramid_.height,
        tile_w_,
        tile_h_,
        gloss_min,
        18.0f,
        pre_flags,
        frame_idx_ & 3u,
        ray_list_cap_,
        cutout_gloss,
    };
    const RtReflPrepPush prep0_pc{0u, ray_list_cap_, off_hit_cap_, 0u};
    const RtReflPrepPush prep1_pc{1u, ray_list_cap_, off_hit_cap_, 0u};
    const u32 comp_flags =
        (in.spec_ao_on ? kRtReflCompFlagSpecAo : 0u) |
        ((BbSettings::EffectiveRtReflectionsDebugMode() == 2) ? kRtReflCompFlagSplitRight : 0u);
    const RtReflCompPush comp_pc{
        in.ssr.d0_dword_offset,
        in.ssr.d1_dword_offset,
        comp_flags,
        (tile_w_ & 0xFFFFu) | ((tile_h_ & 0xFFFFu) << 16u),
        1.0f / float(w),
        1.0f / float(h),
        gloss_min,
        72.0f,
    };

    const u32 full_gx = (w + 7u) >> 3u;
    const u32 full_gy = (h + 7u) >> 3u;

    // Snapshot all Vulkan handles & layouts BY VALUE on the producer thread so the asynchronous
    // `bb:VkRecorder` thread never touches stack locals or `this` after `Execute()` returns!
    const vk::Buffer stats_buf_h{slot.stats_buf.handle};
    const vk::Buffer ctrl_buf_h{indirect_ctrl_.handle};
    const vk::Buffer tlist_buf_h{active_tile_list_.handle};
    const vk::Buffer rlist_buf_h{rt_ray_list_.handle};
    const vk::Buffer ohits_buf_h{off_hits_.handle};
    const vk::Image hiz_img = hiz_pyramid_.img.image;
    const vk::Image rad_img = rad_pyramid_.img.image;
    const vk::Image sky_img = prev_sky_hdr_.img.image;
    const vk::Image tmask_img = tile_mask_.img.image;
    const vk::Image raw_img = refl_raw_.img.image;
    const vk::Image aux_img = refl_raw_aux_.img.image;
    const vk::Image hcur_img = refl_hist_[cur_h].img.image;
    const vk::Image hprv_img = refl_hist_[prev_h].img.image;
    const vk::Image gbcur_img = gbuf_hist_[cur_h].img.image;
    const vk::Image gbprv_img = gbuf_hist_[prev_h].img.image;

    const vk::ImageLayout hiz_old = hiz_pyramid_.layout;
    const vk::ImageLayout rad_old = rad_pyramid_.layout;
    const vk::ImageLayout tmask_old = tile_mask_.layout;
    const vk::ImageLayout raw_old = refl_raw_.layout;
    const vk::ImageLayout aux_old = refl_raw_aux_.layout;
    const vk::ImageLayout hcur_old = refl_hist_[cur_h].layout;
    const vk::ImageLayout gbcur_old = gbuf_hist_[cur_h].layout;

    // Track deterministic end-of-frame layouts on the producer thread.
    hiz_pyramid_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    rad_pyramid_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    tile_mask_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    refl_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    refl_raw_aux_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    refl_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (need_prime) {
        prev_sky_hdr_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        refl_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gbuf_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    const vk::Pipeline hiz_p = *hiz_pipe_;
    const vk::PipelineLayout hiz_pl = *hiz_pipe_layout_;
    const vk::DescriptorSet hiz_ds = slot.hiz_set0;
    const vk::Pipeline rad_p = *rad_pipe_;
    const vk::PipelineLayout rad_pl = *rad_pipe_layout_;
    const vk::DescriptorSet rad_ds = slot.rad_set0;
    const vk::Pipeline prep_p = *prep_pipe_;
    const vk::PipelineLayout prep_pl = *prep_pipe_layout_;
    const vk::DescriptorSet prep_ds = slot.prep_set0;
    const vk::Pipeline ssr_p = *ssr_pipe_;
    const vk::PipelineLayout ssr_pl = *ssr_pipe_layout_;
    const vk::DescriptorSet ssr_ds = slot.ssr_set0;
    const vk::Pipeline trace_op_p = *trace_opaque_pipe_;
    const vk::Pipeline trace_cu_p = *trace_cutout_pipe_;
    const vk::PipelineLayout trace_pl = *trace_pipe_layout_;
    const vk::Pipeline shade_p = *shade_pipe_;
    const vk::PipelineLayout shade_pl = *shade_pipe_layout_;
    const vk::Pipeline temp_p = *temporal_pipe_;
    const vk::PipelineLayout temp_pl = *temporal_pipe_layout_;
    const vk::DescriptorSet temp_ds = slot.temporal_set0;
    const vk::Pipeline at_p = *atrous_pipe_;
    const vk::PipelineLayout at_pl = *atrous_pipe_layout_;
    const vk::DescriptorSet at_ds = slot.atrous_set0;
    const vk::PipelineLayout comp_pl = *comp_pipe_layout_;
    const vk::DescriptorSet comp_ds = slot.comp_set0;
    const u32 tw_v = tile_w_;
    const u32 th_v = tile_h_;

    scheduler_.Record([qpool, stats_buf_h, ctrl_buf_h, tlist_buf_h, rlist_buf_h, ohits_buf_h,
                       use_proxy, proxy_img, need_prime, hybrid_ssr, hiz_img, rad_img, sky_img,
                       tmask_img, raw_img, aux_img, hcur_img, hprv_img, gbcur_img, gbprv_img,
                       hiz_old, rad_old, tmask_old, raw_old, aux_old, hcur_old, gbcur_old, hiz_p,
                       hiz_pl, hiz_ds, rad_p, rad_pl, rad_ds, prep_p, prep_pl, prep_ds, ssr_p,
                       ssr_pl, ssr_ds, trace_op_p, trace_cu_p, trace_pl, trace_sets, shade_p,
                       shade_pl, shade_sets, temp_p, temp_pl, temp_ds, at_p, at_pl, at_ds, pre_pc,
                       prep0_pc, prep1_pc, tw_v, th_v, full_gx,
                       full_gy](vk::CommandBuffer cmdbuf) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto fs_st = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto ind_st = vk::PipelineStageFlagBits2::eDrawIndirect;
        const auto cs_wr = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rw =
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
        const auto ind_rd = vk::AccessFlagBits2::eIndirectCommandRead;
        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageSubresourceRange pyr_mips{vk::ImageAspectFlagBits::eColor, 0u, kPyramidMips,
                                                 0u, 1u};
        const vk::ImageSubresourceRange sky_mips{vk::ImageAspectFlagBits::eColor, 0u, kSkyMips, 0u,
                                                 1u};

        auto make_bar = [](vk::Image img, vk::ImageSubresourceRange rng, vk::ImageLayout old_l,
                           vk::ImageLayout new_l, vk::PipelineStageFlags2 dst_st,
                           vk::AccessFlags2 dst_ac) -> vk::ImageMemoryBarrier2 {
            vk::PipelineStageFlags2 src_st = vk::PipelineStageFlagBits2::eTopOfPipe;
            vk::AccessFlags2 src_ac = vk::AccessFlagBits2::eNone;
            if (old_l == vk::ImageLayout::eGeneral) {
                src_st = vk::PipelineStageFlagBits2::eComputeShader;
                src_ac = vk::AccessFlagBits2::eShaderStorageWrite |
                         vk::AccessFlagBits2::eShaderStorageRead;
            } else if (old_l == vk::ImageLayout::eShaderReadOnlyOptimal) {
                src_st = vk::PipelineStageFlagBits2::eComputeShader |
                         vk::PipelineStageFlagBits2::eFragmentShader;
                src_ac = vk::AccessFlagBits2::eShaderSampledRead;
            }
            return vk::ImageMemoryBarrier2{
                .srcStageMask = src_st,
                .srcAccessMask = src_ac,
                .dstStageMask = dst_st,
                .dstAccessMask = dst_ac,
                .oldLayout = old_l,
                .newLayout = new_l,
                .image = img,
                .subresourceRange = rng,
            };
        };

        if (qpool) {
            cmdbuf.resetQueryPool(qpool, 0u, kQueriesPerFrame);
        }

        // Inter-frame Wavefront hazard guard: `indirect_ctrl_` and the three Wavefront work-lists
        // are single-buffered across frames-in-flight. Ensure Frame N's `dispatchIndirect`
        // (`shade_p`, `trace_*`, `ssr_p`) and compute SSBO reads/writes finish before Frame N+1
        // zeroes `indirect_ctrl_` via `eTransfer` or writes Pass 1 work-lists (prevents Ada
        // `Xid 13: SKEDCHECK36_DEPENDENCE_COUNTER_UNDERFLOW` when heavy `shade_p` overlaps N+1).
        const std::array<vk::BufferMemoryBarrier2, 4> pre_fill_bs{{
            {
                .srcStageMask = ind_st | cs_st,
                .srcAccessMask = ind_rd | cs_rw,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer | cs_st,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | cs_rw,
                .buffer = ctrl_buf_h,
                .offset = 0u,
                .size = sizeof(RtReflIndirectCtrl),
            },
            {
                .srcStageMask = cs_st,
                .srcAccessMask = cs_rw,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rw,
                .buffer = tlist_buf_h,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            },
            {
                .srcStageMask = cs_st,
                .srcAccessMask = cs_rw,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rw,
                .buffer = rlist_buf_h,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            },
            {
                .srcStageMask = cs_st,
                .srcAccessMask = cs_rw,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rw,
                .buffer = ohits_buf_h,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            },
        }};
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(pre_fill_bs.size()),
            .pBufferMemoryBarriers = pre_fill_bs.data(),
        });

        // Zero per-frame atomic ray counters & Wavefront indirect control header on GPU.
        cmdbuf.fillBuffer(stats_buf_h, 0u, sizeof(RtReflGpuCounters), 0u);
        cmdbuf.fillBuffer(ctrl_buf_h, 0u, sizeof(RtReflIndirectCtrl), 0u);
        const std::array<vk::BufferMemoryBarrier2, 2> zero_bs{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rw,
                .buffer = stats_buf_h,
                .offset = 0u,
                .size = sizeof(RtReflGpuCounters),
            },
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rw,
                .buffer = ctrl_buf_h,
                .offset = 0u,
                .size = sizeof(RtReflIndirectCtrl),
            },
        }};

        std::array<vk::ImageMemoryBarrier2, 11> pre_bars{};
        u32 pn = 0u;
        if (use_proxy) {
            pre_bars[pn++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rd,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = proxy_img,
                .subresourceRange = one_mip,
            };
        }
        if (need_prime) {
            pre_bars[pn++] = make_bar(sky_img, sky_mips, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            pre_bars[pn++] = make_bar(hprv_img, one_mip, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            pre_bars[pn++] = make_bar(gbprv_img, one_mip, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
        }
        pre_bars[pn++] = make_bar(hiz_img, pyr_mips, hiz_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        pre_bars[pn++] = make_bar(rad_img, pyr_mips, rad_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        pre_bars[pn++] = make_bar(tmask_img, one_mip, tmask_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        pre_bars[pn++] = make_bar(raw_img, one_mip, raw_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        pre_bars[pn++] = make_bar(aux_img, one_mip, aux_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        pre_bars[pn++] = make_bar(hcur_img, one_mip, hcur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        pre_bars[pn++] = make_bar(gbcur_img, one_mip, gbcur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);

        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(zero_bs.size()),
            .pBufferMemoryBarriers = zero_bs.data(),
            .imageMemoryBarrierCount = pn,
            .pImageMemoryBarriers = pre_bars.data(),
        });

        // Pass 1: Hi-Z + Tile Classification + Wavefront Compaction + Pre-VFX Radiance SPD
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 0u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, hiz_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, hiz_pl, 0u, hiz_ds, {});
        cmdbuf.pushConstants(hiz_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pre_pc), &pre_pc);
        cmdbuf.dispatch(tw_v, th_v, 1u);

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, rad_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, rad_pl, 0u, rad_ds, {});
        cmdbuf.pushConstants(rad_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pre_pc), &pre_pc);
        cmdbuf.dispatch(tw_v, th_v, 1u);

        const std::array<vk::BufferMemoryBarrier2, 3> b_pre_bufs{{
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = cs_rw, .buffer = ctrl_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = tlist_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = cs_rw, .buffer = rlist_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
        }};
        const std::array<vk::ImageMemoryBarrier2, 3> b_pre_imgs{{
            make_bar(hiz_img, pyr_mips, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            make_bar(rad_img, pyr_mips, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
            make_bar(tmask_img, one_mip, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
        }};
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(b_pre_bufs.size()),
            .pBufferMemoryBarriers = b_pre_bufs.data(),
            .imageMemoryBarrierCount = u32(b_pre_imgs.size()),
            .pImageMemoryBarriers = b_pre_imgs.data(),
        });

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, prep_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, prep_pl, 0u, prep_ds, {});
        cmdbuf.pushConstants(prep_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(prep0_pc),
                             &prep0_pc);
        cmdbuf.dispatch(1u, 1u, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 1u);
        }

        const vk::BufferMemoryBarrier2 b_prep0{
            .srcStageMask = cs_st,
            .srcAccessMask = cs_wr,
            .dstStageMask = ind_st | cs_st,
            .dstAccessMask = ind_rd | cs_rw,
            .buffer = ctrl_buf_h,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &b_prep0});

        // Pass 2: Wavefront Indirect Reflections (Granular per-subpass timestamps:
        //   2..3 SSR | 4..5 TraceOpaque | 6..7 TraceCutout | 8..9 ShadeOff)
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 2u);
        }
        if (hybrid_ssr) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ssr_p);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, ssr_pl, 0u, ssr_ds, {});
            cmdbuf.dispatchIndirect(ctrl_buf_h, 0u);

            const std::array<vk::BufferMemoryBarrier2, 2> b_ssr_done{{
                {.srcStageMask = ind_st | cs_st, .srcAccessMask = ind_rd | cs_rw, .dstStageMask = cs_st, .dstAccessMask = cs_rw, .buffer = ctrl_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = rlist_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmdbuf.pipelineBarrier2({
                .bufferMemoryBarrierCount = u32(b_ssr_done.size()),
                .pBufferMemoryBarriers = b_ssr_done.data(),
            });

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, prep_p);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, prep_pl, 0u, prep_ds, {});
            cmdbuf.pushConstants(prep_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(prep0_pc),
                                 &prep0_pc);
            cmdbuf.dispatch(1u, 1u, 1u);

            cmdbuf.pipelineBarrier2(
                {.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &b_prep0});
        }
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 3u);
        }

        // Back-to-back disjoint Opaque (`gl_RayFlagsOpaqueEXT`) + Cutout primary RT dispatches!
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, trace_pl, 0u, trace_sets, {});
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 4u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, trace_op_p);
        cmdbuf.dispatchIndirect(ctrl_buf_h, 16u);
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 5u);
        }
        // Serialize `trace_op_p`'s atomic `ctrl.off_hit_cnt` / `off_hits[]` writes against
        // `trace_cu_p`'s `eDrawIndirect` read on the same 64-byte `ctrl_buf_h` cacheline.
        const std::array<vk::BufferMemoryBarrier2, 2> b_op_to_cu{{
            {.srcStageMask = ind_st | cs_st, .srcAccessMask = ind_rd | cs_rw, .dstStageMask = ind_st | cs_st, .dstAccessMask = ind_rd | cs_rw, .buffer = ctrl_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = cs_rw, .buffer = ohits_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
        }};
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(b_op_to_cu.size()),
            .pBufferMemoryBarriers = b_op_to_cu.data(),
        });
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 6u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, trace_cu_p);
        cmdbuf.dispatchIndirect(ctrl_buf_h, 32u);
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 7u);
        }

        const std::array<vk::BufferMemoryBarrier2, 2> b_trace_to_prep1{{
            {.srcStageMask = ind_st | cs_st, .srcAccessMask = ind_rd | cs_rw, .dstStageMask = cs_st, .dstAccessMask = cs_rw, .buffer = ctrl_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            {.srcStageMask = cs_st, .srcAccessMask = cs_wr, .dstStageMask = cs_st, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = ohits_buf_h, .offset = 0u, .size = VK_WHOLE_SIZE},
        }};
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = u32(b_trace_to_prep1.size()),
            .pBufferMemoryBarriers = b_trace_to_prep1.data(),
        });

        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 8u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, prep_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, prep_pl, 0u, prep_ds, {});
        cmdbuf.pushConstants(prep_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(prep1_pc),
                             &prep1_pc);
        cmdbuf.dispatch(1u, 1u, 1u);

        const vk::BufferMemoryBarrier2 b_prep1{
            .srcStageMask = cs_st,
            .srcAccessMask = cs_wr,
            .dstStageMask = ind_st | cs_st,
            .dstAccessMask = ind_rd | vk::AccessFlagBits2::eShaderStorageRead,
            .buffer = ctrl_buf_h,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &b_prep1});

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, shade_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, shade_pl, 0u, shade_sets, {});
        cmdbuf.dispatchIndirect(ctrl_buf_h, 48u);
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 9u);
        }

        const std::array<vk::ImageMemoryBarrier2, 2> b_trace_done{{
            make_bar(raw_img, one_mip, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            make_bar(aux_img, one_mip, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b_trace_done.size()),
            .pImageMemoryBarriers = b_trace_done.data(),
        });

        // Pass 3: 2x1 Checkerboard Bilateral Reconstruction + Parallax Virtual Temporal Accumulation
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 10u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, temp_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, temp_pl, 0u, temp_ds, {});
        cmdbuf.dispatch(full_gx, full_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 11u);
        }

        const std::array<vk::ImageMemoryBarrier2, 3> b_temp_done{{
            make_bar(hcur_img, one_mip, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
            make_bar(gbcur_img, one_mip, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            make_bar(raw_img, one_mip, vk::ImageLayout::eShaderReadOnlyOptimal,
                     vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b_temp_done.size()),
            .pImageMemoryBarriers = b_temp_done.data(),
        });

        // Pass 4: Roughness-Adaptive 2-Ring A-Trous writing denoised output directly into `refl_raw_`
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 12u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, at_ds, {});
        cmdbuf.dispatch(full_gx, full_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, qpool, 13u);
        }

        const vk::ImageMemoryBarrier2 b_at_done =
            make_bar(raw_img, one_mip, vk::ImageLayout::eGeneral,
                     vk::ImageLayout::eShaderReadOnlyOptimal, fs_st | cs_st, cs_rd);
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &b_at_done,
        });
    });

    // Transition main HDR target back to ColorAttachmentOptimal for Pass 5 additive PBR composite.
    if (!use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                         vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime_.FlushBarriers();
    }

    // Pass 5: Energy-Conserving Bloodborne PBR Signed Additive Delta Composite (100% by-value!)
    scheduler_.Record([use_proxy, proxy_img, qpool, hdr_view, w, h, comp_pipe, comp_pl, comp_ds,
                       comp_pc](vk::CommandBuffer cmdbuf) {
        if (use_proxy) {
            const vk::ImageMemoryBarrier2 p_ca{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &p_ca});
        }

        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eColorAttachmentOutput, qpool, 14u);
        }
        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmdbuf.beginRendering({
            .renderArea = {{0, 0}, {w, h}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        });
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {w, h}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, comp_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, comp_pl, 0u, comp_ds, {});
        cmdbuf.pushConstants(comp_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(comp_pc),
                             &comp_pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eColorAttachmentOutput, qpool, 15u);
        }
    });

    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    scheduler_.GetDynamicState().Invalidate();

    slot.last_used_tick = scheduler_.CurrentTick();
    rt_accel_.NoteConsumerSubmitTick(slot.last_used_tick);
    slot.timing_pending = true;
    slot.hybrid_ssr = hybrid_ssr;

    const float cpu_ms = std::chrono::duration<float, std::milli>(
                             std::chrono::steady_clock::now() - cpu_t0)
                             .count();
    stats_.cpu_ms = (stats_.cpu_ms > 0.0001f) ? (stats_.cpu_ms * 0.85f + cpu_ms * 0.15f) : cpu_ms;
    ran_this_frame_ = true;
    stats_.active = true;
    stats_.mode = static_cast<u8>(rmode);
    stats_.debug_mode = static_cast<u8>(BbSettings::EffectiveRtReflectionsDebugMode());
    stats_.width = w;
    stats_.height = h;
    stats_.hybrid_ssr = hybrid_ssr;
    PublishStats();
    return true;
}

bool VkRtReflectionsPass::ExecuteDebugBlit(u32 debug_mode, vk::Format hdr_format,
                                           vk::ImageView hdr_rt_view, vk::Image proxy_img,
                                           vk::ImageLayout proxy_restore_layout, u32 width,
                                           u32 height) {
    if (debug_mode < 2u || !ran_this_frame_ || !hdr_rt_view || !refl_raw_.view ||
        !refl_raw_aux_.view || !tile_mask_.view || width == 0u || height == 0u) {
        return false;
    }
    const vk::Pipeline dbg_pipe = GetOrCreateDebugPipeline(hdr_format);
    if (!dbg_pipe) {
        return false;
    }
    const u32 cur_h = hist_slot_ & 1u;
    const u32 slot_idx = (ring_cursor_ > 0u) ? ((ring_cursor_ - 1u) % kFramesInFlight) : 0u;
    auto& slot = ring_[slot_idx];

    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo raw_r{VK_NULL_HANDLE, *refl_raw_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo hist_r{VK_NULL_HANDLE, *refl_hist_[cur_h].view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo aux_r{VK_NULL_HANDLE, *refl_raw_aux_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo tm_r{VK_NULL_HANDLE, *tile_mask_.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const std::array<vk::WriteDescriptorSet, 6> writes{{
        {.dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &raw_r},
        {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &hist_r},
        {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &aux_r},
        {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &tm_r},
        {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
    }};
    dev.updateDescriptorSets(writes, {});

    const RtReflDebugPush dpc{
        debug_mode,
        (tile_w_ & 0xFFFFu) | ((tile_h_ & 0xFFFFu) << 16u),
        1.0f / float(std::max(alloc_w_, 1u)),
        1.0f / float(std::max(alloc_h_, 1u)),
    };
    const vk::PipelineLayout dbg_pl = *debug_pipe_layout_;
    const vk::DescriptorSet dbg_ds = slot.debug_set0;

    scheduler_.EndRendering();
    scheduler_.Record([proxy_img, proxy_restore_layout, hdr_rt_view, width, height, dbg_pipe,
                       dbg_pl, dbg_ds, dpc](vk::CommandBuffer cmdbuf) {
        if (proxy_img != VK_NULL_HANDLE) {
            const vk::ImageMemoryBarrier2 to_ca{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllGraphics |
                                vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = proxy_restore_layout,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ca});
        }

        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmdbuf.beginRendering({
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        });
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, dbg_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, dbg_pl, 0u, dbg_ds, {});
        cmdbuf.pushConstants(dbg_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(dpc), &dpc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();

        if (proxy_img != VK_NULL_HANDLE) {
            const vk::ImageMemoryBarrier2 back{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = proxy_restore_layout,
                .image = proxy_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &back});
        }
    });

    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    scheduler_.GetDynamicState().Invalidate();
    slot.last_used_tick = scheduler_.CurrentTick();
    return true;
}

void VkRtReflectionsPass::CapturePostSkyboxSky(vk::ImageView post_hdr_view,
                                               vk::ImageLayout post_hdr_layout, u32 width,
                                               u32 height) {
    if (!ran_this_frame_ || !initialized_ || !sky_cap_pipe_ || !post_hdr_view ||
        !hiz_pyramid_.mip_views[0] || !prev_sky_hdr_.view || !has_prev_cam_ || !prev_cam_.valid ||
        width < 16u || height < 16u) {
        return;
    }

    const u32 slot_idx = (ring_cursor_ > 0u) ? ((ring_cursor_ - 1u) % kFramesInFlight) : 0u;
    auto& slot = ring_[slot_idx];
    if (!slot.sky_cap_set0) {
        return;
    }

    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo hdr_ii{VK_NULL_HANDLE, post_hdr_view, post_hdr_layout};
    const vk::DescriptorImageInfo hiz0_ii{VK_NULL_HANDLE, *hiz_pyramid_.mip_views[0],
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sky_m0{VK_NULL_HANDLE, *prev_sky_hdr_.mip_views[0],
                                         vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sky_m1{VK_NULL_HANDLE, *prev_sky_hdr_.mip_views[1],
                                         vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo sky_m2{VK_NULL_HANDLE, *prev_sky_hdr_.mip_views[2],
                                         vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 7> writes{{
        {.dstSet = slot.sky_cap_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &hdr_ii},
        {.dstSet = slot.sky_cap_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &hiz0_ii},
        {.dstSet = slot.sky_cap_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.sky_cap_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
        {.dstSet = slot.sky_cap_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &sky_m0},
        {.dstSet = slot.sky_cap_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &sky_m1},
        {.dstSet = slot.sky_cap_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &sky_m2},
    }};
    dev.updateDescriptorSets(writes, {});

    const u32 sky_w = prev_sky_hdr_.width;
    const u32 sky_h = prev_sky_hdr_.height;
    const RtReflSkyPush spc{
        sky_w,
        sky_h,
        1.0f / float(std::max(sky_w, 1u)),
        1.0f / float(std::max(sky_h, 1u)),
    };
    const u32 gx = (sky_w + 7u) >> 3u;
    const u32 gy = (sky_h + 7u) >> 3u;

    // Capture 100% raw Vulkan handles by value on the producer thread (async `bb:VkRecorder` safe!).
    const vk::Image sky_img = prev_sky_hdr_.img.image;
    const vk::ImageLayout sky_old = prev_sky_hdr_.layout;
    prev_sky_hdr_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    const vk::Pipeline sky_p = *sky_cap_pipe_;
    const vk::PipelineLayout sky_pl = *sky_cap_pipe_layout_;
    const vk::DescriptorSet sky_ds = slot.sky_cap_set0;

    scheduler_.EndRendering();
    scheduler_.Record([sky_img, sky_old, sky_p, sky_pl, sky_ds, spc, gx,
                       gy](vk::CommandBuffer cmdbuf) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const vk::ImageSubresourceRange sky_mips{vk::ImageAspectFlagBits::eColor, 0u, kSkyMips, 0u,
                                                 1u};
        const vk::ImageMemoryBarrier2 to_gen{
            .srcStageMask = (sky_old == vk::ImageLayout::eUndefined)
                                ? vk::PipelineStageFlagBits2::eTopOfPipe
                                : cs_st,
            .srcAccessMask = (sky_old == vk::ImageLayout::eUndefined)
                                 ? vk::AccessFlagBits2::eNone
                                 : vk::AccessFlagBits2::eShaderSampledRead,
            .dstStageMask = cs_st,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = sky_old,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = sky_img,
            .subresourceRange = sky_mips,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_gen});

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, sky_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, sky_pl, 0u, sky_ds, {});
        cmdbuf.pushConstants(sky_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(spc), &spc);
        cmdbuf.dispatch(gx, gy, 1u);

        const vk::ImageMemoryBarrier2 to_ro{
            .srcStageMask = cs_st,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = sky_img,
            .subresourceRange = sky_mips,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
    });

    scheduler_.BumpDescriptorStateEpoch();
    scheduler_.BumpPushConstantsEpoch();
    slot.last_used_tick = scheduler_.CurrentTick();
    prev_sky_valid_ = true;
    sky_cam_ = prev_cam_;
}

VkRtReflectionsPass::SelfTestReport VkRtReflectionsPass::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!hw_supported_) {
        rep.skipped_no_hw_rt = true;
        rep.passed = true;
        return rep;
    }

    // 1. Build a real 1-quad wall BLAS + TLAS at z = 6.0 m in front of a glossy mirror floor.
    const vk::Device dev = instance_.GetDevice();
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

    // Build a tiny synthetic BLAS + TLAS directly via VkRtAccelManager's own Vulkan device.
    struct TestVertex {
        float pos[3];
        u32 nrm_u8x4;
        u32 uv_s16x2;
    };
    const std::array<TestVertex, 4> verts{{
        {{-6.0f, -2.0f, 6.0f}, 0x00007F7Fu, 0u},
        {{ 6.0f, -2.0f, 6.0f}, 0x00007F7Fu, 0u},
        {{ 6.0f,  6.0f, 6.0f}, 0x00007F7Fu, 0u},
        {{-6.0f,  6.0f, 6.0f}, 0x00007F7Fu, 0u},
    }};
    const std::array<u16, 6> inds{{0u, 1u, 2u, 0u, 2u, 3u}};

    const vk::BufferUsageFlags rt_in_flags =
        vk::BufferUsageFlagBits::eShaderDeviceAddress |
        vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
        vk::BufferUsageFlagBits::eStorageBuffer;
    OwnedBuffer vb = CreateOwnedBuffer(sizeof(verts), rt_in_flags, "RTReflTest:VB");
    OwnedBuffer ib = CreateOwnedBuffer(sizeof(inds), rt_in_flags, "RTReflTest:IB");
    std::memcpy(vb.mapped, verts.data(), sizeof(verts));
    std::memcpy(ib.mapped, inds.data(), sizeof(inds));
    if (!vb.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), vb.alloc, 0u, vb.size_bytes);
    }
    if (!ib.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), ib.alloc, 0u, ib.size_bytes);
    }
    const u64 vb_bda = dev.getBufferAddress({.buffer = vk::Buffer{vb.handle}});
    const u64 ib_bda = dev.getBufferAddress({.buffer = vk::Buffer{ib.handle}});

    // Build BLAS
    const vk::AccelerationStructureGeometryTrianglesDataKHR tri_data{
        .vertexFormat = vk::Format::eR32G32B32Sfloat,
        .vertexData = {.deviceAddress = vb_bda},
        .vertexStride = sizeof(TestVertex),
        .maxVertex = 3u,
        .indexType = vk::IndexType::eUint16,
        .indexData = {.deviceAddress = ib_bda},
    };
    const vk::AccelerationStructureGeometryKHR blas_geo{
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {.triangles = tri_data},
        .flags = vk::GeometryFlagBitsKHR::eOpaque,
    };
    vk::AccelerationStructureBuildGeometryInfoKHR blas_bgi{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &blas_geo,
    };
    const u32 blas_prim = 2u;
    const auto blas_sizes = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, blas_bgi, blas_prim);
    OwnedBuffer blas_buf = CreateOwnedBuffer(
        blas_sizes.accelerationStructureSize,
        vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        "RTReflTest:BLAS");
    vk::AccelerationStructureKHR blas = Check<"create test BLAS">(dev.createAccelerationStructureKHR({
        .buffer = vk::Buffer{blas_buf.handle},
        .offset = 0u,
        .size = blas_sizes.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
    }));
    const u64 blas_addr = dev.getAccelerationStructureAddressKHR({.accelerationStructure = blas});

    // Build TLAS
    vk::AccelerationStructureInstanceKHR inst{};
    inst.transform.matrix = std::array<std::array<float, 4>, 3>{{
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
    }};
    inst.instanceCustomIndex = 0u;
    inst.mask = 0x01u;
    inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    inst.accelerationStructureReference = blas_addr;
    OwnedBuffer inst_buf =
        CreateOwnedBuffer(sizeof(inst), rt_in_flags | vk::BufferUsageFlagBits::eStorageBuffer,
                          "RTReflTest:Inst");
    std::memcpy(inst_buf.mapped, &inst, sizeof(inst));
    if (!inst_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), inst_buf.alloc, 0u, inst_buf.size_bytes);
    }
    const u64 inst_bda = dev.getBufferAddress({.buffer = vk::Buffer{inst_buf.handle}});

    const vk::AccelerationStructureGeometryKHR tlas_geo{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {.instances = {.arrayOfPointers = VK_FALSE, .data = {.deviceAddress = inst_bda}}},
    };
    vk::AccelerationStructureBuildGeometryInfoKHR tlas_bgi{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &tlas_geo,
    };
    const u32 tlas_cnt = 1u;
    const auto tlas_sizes = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, tlas_bgi, tlas_cnt);
    OwnedBuffer tlas_buf = CreateOwnedBuffer(
        tlas_sizes.accelerationStructureSize,
        vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        "RTReflTest:TLAS");
    vk::AccelerationStructureKHR tlas = Check<"create test TLAS">(dev.createAccelerationStructureKHR({
        .buffer = vk::Buffer{tlas_buf.handle},
        .offset = 0u,
        .size = tlas_sizes.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
    }));

    const u64 scratch_align =
        std::max<u64>(instance_.MinAccelScratchOffsetAlignment(), 256ULL);
    const u64 scratch_sz =
        std::max(blas_sizes.buildScratchSize, tlas_sizes.buildScratchSize) + scratch_align;
    OwnedBuffer scratch = CreateOwnedBuffer(
        scratch_sz,
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress,
        "RTReflTest:Scratch");
    const u64 scratch_bda =
        (dev.getBufferAddress({.buffer = vk::Buffer{scratch.handle}}) + scratch_align - 1ULL) &
        ~(scratch_align - 1ULL);

    RtInstanceMeta meta{};
    meta.vb_bda = vb_bda;
    meta.ib_bda = ib_bda;
    meta.vb_stride = sizeof(TestVertex);
    meta.normal_offset = 12u;
    meta.uv0_offset = 16u;
    meta.normal_fmt = 30u;
    meta.material_id = 0u;
    meta.flags = kRtMetaFlagCullNone;
    meta.max_vertex = 3u;
    meta.mask_and_alpha = 0x01u | (0xFFFFu << 16u);
    OwnedBuffer meta_buf =
        CreateOwnedBuffer(sizeof(meta), vk::BufferUsageFlagBits::eStorageBuffer, "RTReflTest:Meta");
    std::memcpy(meta_buf.mapped, &meta, sizeof(meta));
    if (!meta_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), meta_buf.alloc, 0u, meta_buf.size_bytes);
    }

    // Synthetic 64x64 G-Buffer & HDR targets (mirror floor at depth = 0.75 -> z = 4.0 m)
    OwnedImage t_depth = CreateOwnedImage(kW, kH, 1u, vk::Format::eR32Sfloat, "RTReflTest:Depth",
                                          vk::ImageUsageFlagBits::eTransferDst);
    OwnedImage t_gloss = CreateOwnedImage(kW, kH, 1u, vk::Format::eR8G8B8A8Unorm, "RTReflTest:Gloss",
                                          vk::ImageUsageFlagBits::eTransferDst);
    OwnedImage t_norm = CreateOwnedImage(kW, kH, 1u, vk::Format::eR8G8B8A8Unorm, "RTReflTest:Norm",
                                         vk::ImageUsageFlagBits::eTransferDst);
    OwnedImage t_spec = CreateOwnedImage(kW, kH, 1u, vk::Format::eR8G8B8A8Unorm, "RTReflTest:Spec",
                                         vk::ImageUsageFlagBits::eTransferDst);
    OwnedImage t_env = CreateOwnedImage(kW, kH, 1u, vk::Format::eR16G16B16A16Sfloat, "RTReflTest:Env",
                                        vk::ImageUsageFlagBits::eTransferDst);
    OwnedImage t_hdr = CreateOwnedImage(kW, kH, 1u, vk::Format::eR16G16B16A16Sfloat, "RTReflTest:HDR",
                                        vk::ImageUsageFlagBits::eTransferDst |
                                            vk::ImageUsageFlagBits::eColorAttachment);

    OwnedBuffer dir_buf =
        CreateOwnedBuffer(4096ULL, vk::BufferUsageFlagBits::eStorageBuffer, "RTReflTest:DirLight");
    std::memset(dir_buf.mapped, 0, dir_buf.size_bytes);
    auto* df = static_cast<float*>(dir_buf.mapped);
    // LightSet 0: L0_dir = (0, 0.3, -0.95) illuminating the wall at z=6 facing -Z; D0 = bright moon!
    df[0] = 0.0f;
    df[1] = 0.30f;
    df[2] = -0.953939f;
    df[3] = 1.0f;
    df[16] = 2.0f;
    df[17] = 2.2f;
    df[18] = 2.6f;
    df[19] = 1.0f;
    if (!dir_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), dir_buf.alloc, 0u, dir_buf.size_bytes);
    }

    // Real 96-byte `GpuClusteredLight[2]` ABI regression buffer:
    //   [0]: Unmuted warm amber torch at negative-X / positive-Y / positive-Z (exact sign pattern
    //        that turns bright neon cyan if GLSL `GpuClusteredLight` stride drifts from 96 B!).
    //   [1]: Muted poison cyan light (`kClusterLightFlagMuted`) — MUST be ignored by LDS preload!
    OwnedBuffer lights_buf = CreateOwnedBuffer(
        2u * sizeof(GpuClusteredLight), vk::BufferUsageFlagBits::eStorageBuffer,
        "RTReflTest:Lights", /*host_visible=*/true);
    std::array<GpuClusteredLight, 2> test_lights{};
    test_lights[0].pos_view_radius[0] = -10.0f;
    test_lights[0].pos_view_radius[1] = 2.0f;
    test_lights[0].pos_view_radius[2] = 5.5f;
    test_lights[0].pos_view_radius[3] = 14.0f;
    test_lights[0].pos_world_inv_r2[0] = -10.0f;
    test_lights[0].pos_world_inv_r2[1] = 2.0f;
    test_lights[0].pos_world_inv_r2[2] = 5.5f;
    test_lights[0].pos_world_inv_r2[3] = 1.0f / (14.0f * 14.0f);
    test_lights[0].diff_color_spec_exp[0] = 1.6f;
    test_lights[0].diff_color_spec_exp[1] = 0.7f;
    test_lights[0].diff_color_spec_exp[2] = 0.2f;
    test_lights[0].diff_color_spec_exp[3] = 16.0f;
    test_lights[0].meta[0] = 0u;
    test_lights[1].pos_world_inv_r2[0] = 0.0f;
    test_lights[1].pos_world_inv_r2[1] = 0.0f;
    test_lights[1].pos_world_inv_r2[2] = 6.0f;
    test_lights[1].pos_world_inv_r2[3] = 1.0f / (100.0f * 100.0f);
    test_lights[1].diff_color_spec_exp[0] = 0.0f;
    test_lights[1].diff_color_spec_exp[1] = 500.0f;
    test_lights[1].diff_color_spec_exp[2] = 500.0f;
    test_lights[1].meta[0] = kClusterLightFlagMuted;
    std::memcpy(lights_buf.mapped, test_lights.data(), sizeof(test_lights));
    if (!lights_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), lights_buf.alloc, 0u, lights_buf.size_bytes);
    }

    // Build AS + clear synthetic G-Buffer on GPU
    blas_bgi.dstAccelerationStructure = blas;
    blas_bgi.scratchData.deviceAddress = scratch_bda;
    tlas_bgi.dstAccelerationStructure = tlas;
    tlas_bgi.scratchData.deviceAddress = scratch_bda;
    const vk::AccelerationStructureBuildRangeInfoKHR blas_rng{blas_prim, 0u, 0u, 0u};
    const vk::AccelerationStructureBuildRangeInfoKHR tlas_rng{tlas_cnt, 0u, 0u, 0u};
    const vk::AccelerationStructureBuildRangeInfoKHR* blas_rng_p = &blas_rng;
    const vk::AccelerationStructureBuildRangeInfoKHR* tlas_rng_p = &tlas_rng;

    scheduler_.EndRendering();
    scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
        cmdbuf.buildAccelerationStructuresKHR(1u, &blas_bgi, &blas_rng_p);
        const vk::MemoryBarrier2 b2t{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b2t});
        cmdbuf.buildAccelerationStructuresKHR(1u, &tlas_bgi, &tlas_rng_p);
        const vk::MemoryBarrier2 t2cs{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &t2cs});

        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        BatchTransitionImages(
            cmdbuf,
            {
                {&t_depth, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
                {&t_gloss, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
                {&t_norm, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
                {&t_spec, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
                {&t_env, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
                {&t_hdr, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
            });
        // Depth = 0.75 -> with proj_22 = 1.0, proj_23 = -0.5 -> z = -0.5 / (0.75 - 1.0) = 2.0 m!
        cmdbuf.clearColorImage(t_depth.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.75f, 0.0f, 0.0f, 1.0f}}, rng);
        // Gloss = 0.95 (mirror!)
        cmdbuf.clearColorImage(t_gloss.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.95f, 0.0f, 0.0f, 1.0f}}, rng);
        // Flat horizontal mirror floor: N_ws = (0, +1, 0) -> lower-half rays reflect into z=6 wall!
        cmdbuf.clearColorImage(t_norm.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.5f, 1.0f, 0.5f, 1.0f}}, rng);
        cmdbuf.clearColorImage(t_spec.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.6f, 0.6f, 0.6f, 1.0f}}, rng);
        cmdbuf.clearColorImage(t_env.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.05f, 0.06f, 0.08f, 1.0f}}, rng);
        cmdbuf.clearColorImage(t_hdr.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.15f, 0.15f, 0.18f, 1.0f}}, rng);

        const auto rd_st = vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eFragmentShader;
        const auto rd_ac = vk::AccessFlagBits2::eShaderSampledRead;
        BatchTransitionImages(
            cmdbuf,
            {
                {&t_depth, vk::ImageLayout::eShaderReadOnlyOptimal, rd_st, rd_ac},
                {&t_gloss, vk::ImageLayout::eShaderReadOnlyOptimal, rd_st, rd_ac},
                {&t_norm, vk::ImageLayout::eShaderReadOnlyOptimal, rd_st, rd_ac},
                {&t_spec, vk::ImageLayout::eShaderReadOnlyOptimal, rd_st, rd_ac},
                {&t_env, vk::ImageLayout::eShaderReadOnlyOptimal, rd_st, rd_ac},
                {&t_hdr, vk::ImageLayout::eShaderReadOnlyOptimal, rd_st, rd_ac},
            });
    });

    // Run 2 iterations (High Full RT then Medium Hybrid) exercising HiZ, RadSPD, Trace, Temporal, A-Trous.
    CameraMotion::SsrCameraSnapshot cam{};
    cam.valid = true;
    cam.view = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    cam.inv_view = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    cam.proj = {1.0f, -1.0f, 1.0f, -0.5f};

    OwnedBuffer rb_hist = CreateOwnedBuffer(u64(kW) * kH * 8ULL, vk::BufferUsageFlagBits::eTransferDst,
                                            "RTReflTest:ReadbackHist");

    for (u32 iter = 0u; iter < 2u; ++iter) {
        const bool is_hybrid = (iter == 1u);
        const u32 cur_h = iter & 1u;
        const u32 prev_h = cur_h ^ 1u;
        auto& slot = ring_[iter];

        RtReflTraceUbo tubo{};
        std::memcpy(tubo.cur_inv_view_row0, &cam.inv_view[0], 16u);
        std::memcpy(tubo.cur_inv_view_row1, &cam.inv_view[4], 16u);
        std::memcpy(tubo.cur_inv_view_row2, &cam.inv_view[8], 16u);
        std::memcpy(tubo.cur_view_row0, &cam.view[0], 16u);
        std::memcpy(tubo.cur_view_row1, &cam.view[4], 16u);
        std::memcpy(tubo.cur_view_row2, &cam.view[8], 16u);
        std::memcpy(tubo.cur_proj, cam.proj.data(), 16u);
        tubo.cur_jitter_inv_dims[2] = 1.0f / float(kW);
        tubo.cur_jitter_inv_dims[3] = 1.0f / float(kH);
        tubo.dims[0] = kW;
        tubo.dims[1] = kH;
        tubo.dims[2] = tile_w_;
        tubo.dims[3] = tile_h_;
        tubo.params0[0] = kRtReflTraceFlagHasDirLight | kRtReflTraceFlagHasClusterLights |
                          kRtReflTraceFlagFullRes |
                          (is_hybrid ? kRtReflTraceFlagHybridSsr : 0u);
        tubo.params0[1] = iter;
        tubo.params0[2] = 2u;
        tubo.params1[1] = kPyramidMips - 1u;
        tubo.params1[2] = kPyramidMips - 1u;
        tubo.params1[3] = 24u;
        tubo.tunings[0] = 24.0f;
        tubo.tunings[1] = 80.0f;
        tubo.tunings[2] = 36.0f;
        tubo.tunings[3] = kRtReflDefaultGlossMin;
        const float cg_test = kRtReflCutoutGlossHigh;
        tubo.wf_caps[0] = ray_list_cap_;
        tubo.wf_caps[1] = off_hit_cap_;
        std::memcpy(&tubo.wf_caps[2], &cg_test, sizeof(float));
        std::memcpy(slot.trace_ubo.mapped, &tubo, sizeof(tubo));

        RtReflDenoiseUbo dubo{};
        dubo.reproject_row0[0] = 1.0f;
        dubo.reproject_row1[1] = 1.0f;
        dubo.reproject_row2[2] = 1.0f;
        std::memcpy(dubo.cur_proj, cam.proj.data(), 16u);
        std::memcpy(dubo.prev_proj, cam.proj.data(), 16u);
        dubo.dims[0] = kW;
        dubo.dims[1] = kH;
        dubo.dims[2] = tile_w_;
        dubo.dims[3] = tile_h_;
        dubo.ctrl[0] = kRtReflDenoiseFlagFullRes | kRtReflDenoiseFlagParallaxReproj |
                       (iter > 0u ? kRtReflDenoiseFlagHistValid : 0u);
        dubo.ctrl[1] = iter & 1u;
        const float mh = 16.0f;
        std::memcpy(&dubo.ctrl[3], &mh, sizeof(float));
        dubo.atrous[0] = 0.75f;
        dubo.atrous[1] = 32.0f;
        dubo.atrous[2] = 0.06f;
        dubo.atrous[3] = 14.0f;
        dubo.inv_dims[0] = 1.0f / float(kW);
        dubo.inv_dims[1] = 1.0f / float(kH);
        dubo.inv_dims[2] = kRtReflDefaultGlossMin;
        dubo.inv_dims[3] = 1.0f / float(std::max((kW + 1u) >> 1u, 1u));
        std::memcpy(slot.denoise_ubo.mapped, &dubo, sizeof(dubo));

        const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, *t_depth.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gls_ii{VK_NULL_HANDLE, *t_gloss.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, *t_norm.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo spc_ii{VK_NULL_HANDLE, *t_spec.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo env_ii{VK_NULL_HANDLE, *t_env.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo hdr_ii{VK_NULL_HANDLE, *t_hdr.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g0_ii{VK_NULL_HANDLE, *fallback_tex_view_, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo hiz_all{VK_NULL_HANDLE, *hiz_pyramid_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rad_all{VK_NULL_HANDLE, *rad_pyramid_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo tm_g{VK_NULL_HANDLE, *tile_mask_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo tm_r{VK_NULL_HANDLE, *tile_mask_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo raw_g{VK_NULL_HANDLE, *refl_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo raw_r{VK_NULL_HANDLE, *refl_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo aux_g{VK_NULL_HANDLE, *refl_raw_aux_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo aux_r{VK_NULL_HANDLE, *refl_raw_aux_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo h_cg{VK_NULL_HANDLE, *refl_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo h_cr{VK_NULL_HANDLE, *refl_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo h_pr{VK_NULL_HANDLE, *refl_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo g_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};

        std::array<vk::DescriptorImageInfo, kPyramidMips> hm{};
        std::array<vk::DescriptorImageInfo, kPyramidMips> rm{};
        for (u32 m = 0u; m < kPyramidMips; ++m) {
            hm[m] = {VK_NULL_HANDLE, *hiz_pyramid_.mip_views[m], vk::ImageLayout::eGeneral};
            rm[m] = {VK_NULL_HANDLE, *rad_pyramid_.mip_views[m], vk::ImageLayout::eGeneral};
        }
        const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
            .accelerationStructureCount = 1u,
            .pAccelerationStructures = &tlas,
        };
        const vk::DescriptorBufferInfo meta_bi{vk::Buffer{meta_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo inst_bi{vk::Buffer{inst_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.trace_ubo.handle}, 0u, sizeof(tubo)};
        const vk::DescriptorBufferInfo dubo_bi{vk::Buffer{slot.denoise_ubo.handle}, 0u, sizeof(dubo)};
        const vk::DescriptorBufferInfo dum_bi{vk::Buffer{dummy_ssbo_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo lights_bi{vk::Buffer{lights_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo dir_bi{vk::Buffer{dir_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u, sizeof(RtReflGpuCounters)};
        const vk::DescriptorBufferInfo ctrl_bi{vk::Buffer{indirect_ctrl_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo tlist_bi{vk::Buffer{active_tile_list_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo rlist_bi{vk::Buffer{rt_ray_list_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo ohits_bi{vk::Buffer{off_hits_.handle}, 0u, VK_WHOLE_SIZE};

        const vk::DescriptorImageInfo sky_ro{VK_NULL_HANDLE, *fallback_tex_view_,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        std::array<vk::WriteDescriptorSet, 112> ws{};
        u32 wn = 0u;
        auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorImageInfo* ii) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
        };
        auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorBufferInfo* bi) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
        };
        pi(slot.hiz_set0, 0u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.hiz_set0, 1u, vk::DescriptorType::eSampledImage, &gls_ii);
        pi(slot.hiz_set0, 2u, vk::DescriptorType::eSampler, &sp_ii);
        for (u32 m = 0u; m < 4u; ++m) pi(slot.hiz_set0, 3u + m, vk::DescriptorType::eStorageImage, &hm[m]);
        pi(slot.hiz_set0, 7u, vk::DescriptorType::eStorageImage, &tm_g);
        pb(slot.hiz_set0, 8u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        pb(slot.hiz_set0, 9u, vk::DescriptorType::eStorageBuffer, &tlist_bi);
        pb(slot.hiz_set0, 10u, vk::DescriptorType::eStorageBuffer, &rlist_bi);
        pi(slot.hiz_set0, 11u, vk::DescriptorType::eSampledImage, &spc_ii);

        pi(slot.rad_set0, 0u, vk::DescriptorType::eSampledImage, &hdr_ii);
        pi(slot.rad_set0, 1u, vk::DescriptorType::eSampler, &sl_ii);
        for (u32 m = 0u; m < 4u; ++m) pi(slot.rad_set0, 2u + m, vk::DescriptorType::eStorageImage, &rm[m]);

        pb(slot.prep_set0, 0u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);

        pb(slot.ssr_set0, 0u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        pi(slot.ssr_set0, 1u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.ssr_set0, 2u, vk::DescriptorType::eSampledImage, &hiz_all);
        pi(slot.ssr_set0, 3u, vk::DescriptorType::eSampledImage, &rad_all);
        pi(slot.ssr_set0, 4u, vk::DescriptorType::eSampledImage, &gls_ii);
        pi(slot.ssr_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.ssr_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.ssr_set0, 7u, vk::DescriptorType::eSampler, &sl_ii);
        pb(slot.ssr_set0, 8u, vk::DescriptorType::eStorageBuffer, &lights_bi);
        pb(slot.ssr_set0, 9u, vk::DescriptorType::eStorageBuffer, &tlist_bi);
        pb(slot.ssr_set0, 10u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        pb(slot.ssr_set0, 11u, vk::DescriptorType::eStorageBuffer, &rlist_bi);
        pi(slot.ssr_set0, 12u, vk::DescriptorType::eStorageImage, &raw_g);
        pi(slot.ssr_set0, 13u, vk::DescriptorType::eStorageImage, &aux_g);
        pb(slot.ssr_set0, 14u, vk::DescriptorType::eStorageBuffer, &st_bi);
        pi(slot.ssr_set0, 15u, vk::DescriptorType::eSampledImage, &hdr_ii);

        ws[wn++] = {.pNext = &as_w, .dstSet = slot.trace_set0, .dstBinding = 0u, .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
        pb(slot.trace_set0, 2u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        pi(slot.trace_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.trace_set0, 4u, vk::DescriptorType::eSampledImage, &rad_all);
        pi(slot.trace_set0, 5u, vk::DescriptorType::eSampledImage, &gls_ii);
        pi(slot.trace_set0, 6u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.trace_set0, 7u, vk::DescriptorType::eSampledImage, &spc_ii);
        pi(slot.trace_set0, 8u, vk::DescriptorType::eSampledImage, &env_ii);
        pi(slot.trace_set0, 9u, vk::DescriptorType::eSampledImage, &g0_ii);
        pi(slot.trace_set0, 10u, vk::DescriptorType::eSampledImage, &sky_ro);
        pi(slot.trace_set0, 11u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.trace_set0, 12u, vk::DescriptorType::eSampler, &sl_ii);
        pb(slot.trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &lights_bi);
        pb(slot.trace_set0, 14u, vk::DescriptorType::eStorageBuffer, &dir_bi);
        pb(slot.trace_set0, 15u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pi(slot.trace_set0, 16u, vk::DescriptorType::eStorageImage, &raw_g);
        pi(slot.trace_set0, 17u, vk::DescriptorType::eStorageImage, &aux_g);
        pb(slot.trace_set0, 18u, vk::DescriptorType::eStorageBuffer, &st_bi);
        pb(slot.trace_set0, 19u, vk::DescriptorType::eStorageBuffer, &rlist_bi);
        pb(slot.trace_set0, 20u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        pb(slot.trace_set0, 21u, vk::DescriptorType::eStorageBuffer, &ohits_bi);
        pi(slot.trace_set0, 22u, vk::DescriptorType::eSampledImage, &hdr_ii);

        ws[wn++] = {.pNext = &as_w, .dstSet = slot.shade_set0, .dstBinding = 0u, .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.shade_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
        pb(slot.shade_set0, 2u, vk::DescriptorType::eStorageBuffer, &inst_bi);
        pb(slot.shade_set0, 3u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        pi(slot.shade_set0, 4u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.shade_set0, 5u, vk::DescriptorType::eSampledImage, &gls_ii);
        pi(slot.shade_set0, 6u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.shade_set0, 7u, vk::DescriptorType::eSampledImage, &spc_ii);
        pi(slot.shade_set0, 8u, vk::DescriptorType::eSampledImage, &env_ii);
        pi(slot.shade_set0, 9u, vk::DescriptorType::eSampledImage, &g0_ii);
        pi(slot.shade_set0, 10u, vk::DescriptorType::eSampler, &sp_ii);
        pb(slot.shade_set0, 11u, vk::DescriptorType::eStorageBuffer, &lights_bi);
        pb(slot.shade_set0, 12u, vk::DescriptorType::eStorageBuffer, &dir_bi);
        pb(slot.shade_set0, 13u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pb(slot.shade_set0, 14u, vk::DescriptorType::eStorageBuffer, &ctrl_bi);
        pb(slot.shade_set0, 15u, vk::DescriptorType::eStorageBuffer, &ohits_bi);
        pi(slot.shade_set0, 16u, vk::DescriptorType::eStorageImage, &raw_g);
        pi(slot.shade_set0, 17u, vk::DescriptorType::eStorageImage, &aux_g);

        pb(slot.temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
        pi(slot.temporal_set0, 1u, vk::DescriptorType::eSampledImage, &raw_r);
        pi(slot.temporal_set0, 2u, vk::DescriptorType::eSampledImage, &aux_r);
        pi(slot.temporal_set0, 3u, vk::DescriptorType::eSampledImage, &h_pr);
        pi(slot.temporal_set0, 4u, vk::DescriptorType::eSampledImage, &g_pr);
        pi(slot.temporal_set0, 5u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.temporal_set0, 6u, vk::DescriptorType::eSampledImage, &gls_ii);
        pi(slot.temporal_set0, 7u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.temporal_set0, 8u, vk::DescriptorType::eSampledImage, &tm_r);
        pi(slot.temporal_set0, 9u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.temporal_set0, 10u, vk::DescriptorType::eSampler, &sl_ii);
        pi(slot.temporal_set0, 11u, vk::DescriptorType::eStorageImage, &h_cg);
        pi(slot.temporal_set0, 12u, vk::DescriptorType::eStorageImage, &g_cg);
        pi(slot.temporal_set0, 13u, vk::DescriptorType::eSampledImage, &spc_ii);
        pi(slot.temporal_set0, 14u, vk::DescriptorType::eSampledImage, &g_pr);

        pb(slot.atrous_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
        pi(slot.atrous_set0, 1u, vk::DescriptorType::eSampledImage, &h_cr);
        pi(slot.atrous_set0, 2u, vk::DescriptorType::eSampledImage, &g_cr);
        pi(slot.atrous_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.atrous_set0, 4u, vk::DescriptorType::eSampledImage, &gls_ii);
        pi(slot.atrous_set0, 5u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.atrous_set0, 6u, vk::DescriptorType::eSampledImage, &tm_r);
        pi(slot.atrous_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.atrous_set0, 8u, vk::DescriptorType::eStorageImage, &raw_g);
        dev.updateDescriptorSets(wn, ws.data(), 0u, nullptr);

        const bool has_bl = (bindless_ != nullptr && bindless_->IsAvailable());
        const vk::DescriptorSet set2_ds = has_bl ? bindless_->DescriptorSet() : fallback_set2_;
        const std::array<vk::DescriptorSet, 3> tsets{slot.trace_set0, empty_set1_, set2_ds};
        const std::array<vk::DescriptorSet, 3> ssets{slot.shade_set0, empty_set1_, set2_ds};
        const RtReflPrePush pre_pc{
            kW,
            kH,
            hiz_pyramid_.width,
            hiz_pyramid_.height,
            tile_w_,
            tile_h_,
            kRtReflDefaultGlossMin,
            18.0f,
            kRtReflPreFlagFullRes | (is_hybrid ? kRtReflPreFlagHybridSsr : 0u),
            iter & 1u,
            ray_list_cap_,
            cg_test,
        };
        const RtReflPrepPush prep0_pc{0u, ray_list_cap_, off_hit_cap_, 0u};
        const RtReflPrepPush prep1_pc{1u, ray_list_cap_, off_hit_cap_, 0u};

        scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
            const auto cs = vk::PipelineStageFlagBits2::eComputeShader;
            const auto ind_st = vk::PipelineStageFlagBits2::eDrawIndirect;
            const auto wr = vk::AccessFlagBits2::eShaderStorageWrite;
            const auto rw = vk::AccessFlagBits2::eShaderStorageRead | wr;
            const auto rd = vk::AccessFlagBits2::eShaderSampledRead;
            const auto ind_rd = vk::AccessFlagBits2::eIndirectCommandRead;
            const vk::Buffer ctrl_h{indirect_ctrl_.handle};
            const vk::Buffer tlist_h{active_tile_list_.handle};
            const vk::Buffer rlist_h{rt_ray_list_.handle};
            const vk::Buffer ohits_h{off_hits_.handle};

            const std::array<vk::BufferMemoryBarrier2, 4> pre_fill{{
                {.srcStageMask = ind_st | cs, .srcAccessMask = ind_rd | rw, .dstStageMask = vk::PipelineStageFlagBits2::eTransfer | cs, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | rw, .buffer = ctrl_h, .offset = 0u, .size = sizeof(RtReflIndirectCtrl)},
                {.srcStageMask = cs, .srcAccessMask = rw, .dstStageMask = cs, .dstAccessMask = rw, .buffer = tlist_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = rw, .dstStageMask = cs, .dstAccessMask = rw, .buffer = rlist_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = rw, .dstStageMask = cs, .dstAccessMask = rw, .buffer = ohits_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = u32(pre_fill.size()), .pBufferMemoryBarriers = pre_fill.data()});

            cmdbuf.fillBuffer(vk::Buffer{slot.stats_buf.handle}, 0u, sizeof(RtReflGpuCounters), 0u);
            cmdbuf.fillBuffer(ctrl_h, 0u, sizeof(RtReflIndirectCtrl), 0u);
            const std::array<vk::BufferMemoryBarrier2, 2> zbs{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = cs, .dstAccessMask = rw, .buffer = vk::Buffer{slot.stats_buf.handle}, .offset = 0u, .size = sizeof(RtReflGpuCounters)},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = cs, .dstAccessMask = rw, .buffer = ctrl_h, .offset = 0u, .size = sizeof(RtReflIndirectCtrl)},
            }};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = u32(zbs.size()), .pBufferMemoryBarriers = zbs.data()});

            if (iter == 0u) {
                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&refl_hist_[prev_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                        {&gbuf_hist_[prev_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    });
            }
            BatchTransitionImages(
                cmdbuf,
                {
                    {&hiz_pyramid_, vk::ImageLayout::eGeneral, cs, wr},
                    {&rad_pyramid_, vk::ImageLayout::eGeneral, cs, wr},
                    {&tile_mask_, vk::ImageLayout::eGeneral, cs, wr},
                    {&refl_raw_, vk::ImageLayout::eGeneral, cs, wr},
                    {&refl_raw_aux_, vk::ImageLayout::eGeneral, cs, wr},
                    {&refl_hist_[cur_h], vk::ImageLayout::eGeneral, cs, wr},
                    {&gbuf_hist_[cur_h], vk::ImageLayout::eGeneral, cs, wr},
                });
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *hiz_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *hiz_pipe_layout_, 0u, slot.hiz_set0, {});
            cmdbuf.pushConstants(*hiz_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pre_pc), &pre_pc);
            cmdbuf.dispatch(tile_w_, tile_h_, 1u);

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *rad_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *rad_pipe_layout_, 0u, slot.rad_set0, {});
            cmdbuf.pushConstants(*rad_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pre_pc), &pre_pc);
            cmdbuf.dispatch(tile_w_, tile_h_, 1u);

            const std::array<vk::BufferMemoryBarrier2, 3> pb0{{
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = rw, .buffer = ctrl_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = tlist_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = rw, .buffer = rlist_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = u32(pb0.size()), .pBufferMemoryBarriers = pb0.data()});
            BatchTransitionImages(
                cmdbuf,
                {
                    {&hiz_pyramid_, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    {&rad_pyramid_, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    {&tile_mask_, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                });

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *prep_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *prep_pipe_layout_, 0u, slot.prep_set0, {});
            cmdbuf.pushConstants(*prep_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(prep0_pc), &prep0_pc);
            cmdbuf.dispatch(1u, 1u, 1u);

            const vk::BufferMemoryBarrier2 bp0{
                .srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = ind_st | cs,
                .dstAccessMask = ind_rd | rw, .buffer = ctrl_h, .offset = 0u, .size = VK_WHOLE_SIZE};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &bp0});

            if (is_hybrid) {
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *ssr_pipe_);
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *ssr_pipe_layout_, 0u, slot.ssr_set0, {});
                cmdbuf.dispatchIndirect(ctrl_h, 0u);
                const std::array<vk::BufferMemoryBarrier2, 2> sb{{
                    {.srcStageMask = ind_st | cs, .srcAccessMask = ind_rd | rw, .dstStageMask = cs, .dstAccessMask = rw, .buffer = ctrl_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                    {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = rlist_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                }};
                cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = u32(sb.size()), .pBufferMemoryBarriers = sb.data()});
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *prep_pipe_);
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *prep_pipe_layout_, 0u, slot.prep_set0, {});
                cmdbuf.pushConstants(*prep_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(prep0_pc), &prep0_pc);
                cmdbuf.dispatch(1u, 1u, 1u);
                cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &bp0});
            }

            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *trace_pipe_layout_, 0u, tsets, {});
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *trace_opaque_pipe_);
            cmdbuf.dispatchIndirect(ctrl_h, 16u);
            const std::array<vk::BufferMemoryBarrier2, 2> op_cu{{
                {.srcStageMask = ind_st | cs, .srcAccessMask = ind_rd | rw, .dstStageMask = ind_st | cs, .dstAccessMask = ind_rd | rw, .buffer = ctrl_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = rw, .buffer = ohits_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = u32(op_cu.size()), .pBufferMemoryBarriers = op_cu.data()});
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *trace_cutout_pipe_);
            cmdbuf.dispatchIndirect(ctrl_h, 32u);

            const std::array<vk::BufferMemoryBarrier2, 2> tb{{
                {.srcStageMask = ind_st | cs, .srcAccessMask = ind_rd | rw, .dstStageMask = cs, .dstAccessMask = rw, .buffer = ctrl_h, .offset = 0u, .size = VK_WHOLE_SIZE},
                {.srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = cs, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead, .buffer = ohits_h, .offset = 0u, .size = VK_WHOLE_SIZE},
            }};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = u32(tb.size()), .pBufferMemoryBarriers = tb.data()});

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *prep_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *prep_pipe_layout_, 0u, slot.prep_set0, {});
            cmdbuf.pushConstants(*prep_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(prep1_pc), &prep1_pc);
            cmdbuf.dispatch(1u, 1u, 1u);

            const vk::BufferMemoryBarrier2 bp1{
                .srcStageMask = cs, .srcAccessMask = wr, .dstStageMask = ind_st | cs,
                .dstAccessMask = ind_rd | vk::AccessFlagBits2::eShaderStorageRead, .buffer = ctrl_h,
                .offset = 0u, .size = VK_WHOLE_SIZE};
            cmdbuf.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &bp1});

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *shade_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *shade_pipe_layout_, 0u, ssets, {});
            cmdbuf.dispatchIndirect(ctrl_h, 48u);

            BatchTransitionImages(
                cmdbuf,
                {
                    {&refl_raw_, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    {&refl_raw_aux_, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                });
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *temporal_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *temporal_pipe_layout_, 0u, slot.temporal_set0, {});
            cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);

            BatchTransitionImages(
                cmdbuf,
                {
                    {&refl_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    {&gbuf_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    {&refl_raw_, vk::ImageLayout::eGeneral, cs, wr},
                });
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *atrous_pipe_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u, slot.atrous_set0, {});
            cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);

            if (iter == 0u) {
                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&refl_hist_[cur_h], vk::ImageLayout::eTransferSrcOptimal,
                         vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead},
                    });
                const vk::BufferImageCopy bic{
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                    .imageExtent = {kW, kH, 1u},
                };
                cmdbuf.copyImageToBuffer(refl_hist_[cur_h].img.image,
                                         vk::ImageLayout::eTransferSrcOptimal,
                                         vk::Buffer{rb_hist.handle}, 1u, &bic);
                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&refl_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd},
                    });
            }
        });
        scheduler_.Finish();

        if (!slot.stats_buf.is_coherent) {
            vmaInvalidateAllocation(instance_.GetAllocator(), slot.stats_buf.alloc, 0u,
                                    sizeof(RtReflGpuCounters));
        }
        RtReflGpuCounters cnt{};
        std::memcpy(&cnt, slot.stats_buf.mapped, sizeof(cnt));
        if (iter == 0u) {
            rep.rt_rays_high = cnt.rt_rays;
        } else {
            rep.ssr_hits_medium = cnt.ssr_hits;
        }
    }

    // Inspect center pixel of `refl_hist_[0]` (RGBA16F) to confirm live radiance + hit distance!
    if (!rb_hist.is_coherent) {
        vmaInvalidateAllocation(instance_.GetAllocator(), rb_hist.alloc, 0u, rb_hist.size_bytes);
    }
    auto half_to_float = [](u16 h) -> float {
        const u32 sign = (u32(h) & 0x8000u) << 16u;
        const u32 exp = (h >> 10u) & 0x1Fu;
        const u32 mant = h & 0x3FFu;
        u32 bits = 0u;
        if (exp == 0u) {
            bits = sign;
        } else if (exp == 31u) {
            bits = sign | 0x7F800000u | (mant << 13u);
        } else {
            bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
        }
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    };
    const auto* px16 = static_cast<const u16*>(rb_hist.mapped);
    float peak_cyan_ratio = 0.0f;
    for (u32 i = 0u; i < kW * kH; ++i) {
        const float r = half_to_float(px16[i * 4u + 0u]);
        const float g = half_to_float(px16[i * 4u + 1u]);
        const float b = half_to_float(px16[i * 4u + 2u]);
        const float hd = half_to_float(px16[i * 4u + 3u]);
        const float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        if (std::isfinite(lum)) {
            rep.peak_refl_luma = std::max(rep.peak_refl_luma, lum);
            if (lum > 0.25f) {
                peak_cyan_ratio = std::max(peak_cyan_ratio, std::min(g, b) / std::max(r, 0.01f));
            }
        }
        if (std::isfinite(hd) && hd < 99.0f) {
            rep.peak_hit_dist_m = std::max(rep.peak_hit_dist_m, hd);
        }
    }

    rep.vram_while_active_bytes = TotalAllocatedVramBytes();

    // Cleanup synthetic test resources BEFORE verifying `ReleaseDisabledTargets(true)` == 0 B!
    dev.destroyAccelerationStructureKHR(tlas);
    dev.destroyAccelerationStructureKHR(blas);
    DestroyOwnedBufferNow(vb);
    DestroyOwnedBufferNow(ib);
    DestroyOwnedBufferNow(blas_buf);
    DestroyOwnedBufferNow(inst_buf);
    DestroyOwnedBufferNow(tlas_buf);
    DestroyOwnedBufferNow(scratch);
    DestroyOwnedBufferNow(meta_buf);
    DestroyOwnedBufferNow(dir_buf);
    DestroyOwnedBufferNow(lights_buf);
    DestroyOwnedBufferNow(rb_hist);
    DestroyOwnedImageNow(t_depth);
    DestroyOwnedImageNow(t_gloss);
    DestroyOwnedImageNow(t_norm);
    DestroyOwnedImageNow(t_spec);
    DestroyOwnedImageNow(t_env);
    DestroyOwnedImageNow(t_hdr);

    ReleaseDisabledTargets(/*wait_idle=*/true);
    rep.vram_after_release_bytes = TotalAllocatedVramBytes();

    if (rep.rt_rays_high == 0u) {
        rep.failure_reason = "Expected rt_rays_high > 0 on mirror floor";
        return rep;
    }
    if (rep.peak_refl_luma <= 0.01f || rep.peak_refl_luma > 8.0f) {
        rep.failure_reason = "Unexpected peak_refl_luma (expected 0.01..8.0, muted poison or ABI drift!)";
        return rep;
    }
    if (peak_cyan_ratio > 3.5f) {
        rep.failure_reason = "Detected cyan color corruption in offscreen shade (GpuClusteredLight ABI mismatch!)";
        return rep;
    }
    if (rep.peak_hit_dist_m <= 0.1f) {
        rep.failure_reason = "Expected peak_hit_dist_m > 0.1 m from hit wall";
        return rep;
    }
    if (rep.vram_after_release_bytes != 0u) {
        rep.failure_reason = "Expected 0 B VRAM after ReleaseDisabledTargets(true)";
        return rep;
    }

    rep.passed = true;
    return rep;
}

} // namespace Vulkan

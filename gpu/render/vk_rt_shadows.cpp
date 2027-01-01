// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3A (v1.3.9-beta): Hardware Ray-Traced Shadows (`VK_KHR_ray_query`) + SVGF Denoiser.
#include "render/vk_rt_shadows.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "bbgpu/shaders/rt_shadows_atrous_comp.h"
#include "bbgpu/shaders/rt_shadows_local_comp.h"
#include "bbgpu/shaders/rt_shadows_moon_comp.h"
#include "bbgpu/shaders/rt_shadows_moon_omm2_comp.h"
#include "bbgpu/shaders/rt_shadows_temporal_comp.h"
#include "common/alignment.h"
#include "render/pipeline_cache.h"
#include "render/rt_accel_types.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

std::mutex g_rt_shadows_stats_mutex;
RtShadowsStatsSnapshot g_rt_shadows_stats{};

void PublishRtShadowsStatsGlobal(const RtShadowsStatsSnapshot& s) noexcept {
    std::scoped_lock lk{g_rt_shadows_stats_mutex};
    g_rt_shadows_stats = s;
}

[[nodiscard]] u64 BytesPerPixel(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR8G8Unorm:
        return 2ULL;
    case vk::Format::eR16G16Sfloat:
    case vk::Format::eR32Uint:
    case vk::Format::eR32Sfloat:
    case vk::Format::eD32Sfloat:
    case vk::Format::eR8G8B8A8Unorm:
        return 4ULL;
    case vk::Format::eR16G16B16A16Sfloat:
        return 8ULL;
    default:
        return 4ULL;
    }
}

struct RtShadowDiagEnv {
    bool moon_trace{true};
    bool moon_hybrid{false};
    bool local_trace{true};
    bool cutout_opaque{false};
    u32 local_max_rays_override{0u};
};

[[nodiscard]] const RtShadowDiagEnv& GetRtShadowDiagEnv() noexcept {
    static const RtShadowDiagEnv env = [] {
        RtShadowDiagEnv e{};
        e.moon_trace = ParseRtBoolEnv(std::getenv("BB_RT_MOON_TRACE"), true);
        // Pure 100% hardware RT Moon rays by default (OMM-accelerated coherent parallel rays):
        // Bloodborne's tight 2015 CSM Cascade 0/1 frustum clips tall trees/cathedrals and causes
        // a camera-following horizontal shadow front right at `vz == split0` (~10-14 m).
        // Opt-in legacy hybrid pre-classification remains available via `BB_RT_MOON_HYBRID=1`.
        e.moon_hybrid = ParseRtBoolEnv(std::getenv("BB_RT_MOON_HYBRID"), false);
        e.local_trace = ParseRtBoolEnv(std::getenv("BB_RT_LOCAL_TRACE"), true);
        e.cutout_opaque = ParseRtBoolEnv(std::getenv("BB_RT_CUTOUT_OPAQUE"), false);
        e.local_max_rays_override = ParseRtLocalMaxRaysEnv(std::getenv("BB_RT_LOCAL_MAX_RAYS"));
        if (!e.moon_trace || e.moon_hybrid || !e.local_trace || e.cutout_opaque ||
            e.local_max_rays_override != 0u) {
            std::printf("[RTShadows:DiagEnv] moon_trace=%d moon_hybrid=%d local_trace=%d "
                        "cutout_opaque=%d local_max_rays=%u\n",
                        int(e.moon_trace), int(e.moon_hybrid), int(e.local_trace),
                        int(e.cutout_opaque), e.local_max_rays_override);
        }
        return e;
    }();
    return env;
}

} // namespace

VkRtShadowsPass::VkRtShadowsPass(const Instance& instance, Scheduler& scheduler,
                                 VkRtAccelManager& rt_accel, BindlessRegistry* bindless,
                                 PipelineCache* pipeline_cache)
    : instance_{instance}, scheduler_{scheduler}, rt_accel_{rt_accel}, bindless_{bindless},
      pipeline_cache_{pipeline_cache}, hw_supported_{instance.IsRayTracingSupported()} {
    timestamp_period_ns_ =
        static_cast<double>(instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    stats_.hw_supported = hw_supported_;
    PublishStats();
}

VkRtShadowsPass::~VkRtShadowsPass() {
    ReleaseDisabledTargets(/*wait_idle=*/true);
}

RtShadowsStatsSnapshot VkRtShadowsPass::SnapshotStatsGlobal() noexcept {
    std::scoped_lock lk{g_rt_shadows_stats_mutex};
    return g_rt_shadows_stats;
}

void VkRtShadowsPass::PublishStats() const noexcept {
    RtShadowsStatsSnapshot snap = stats_;
    snap.hw_supported = hw_supported_;
    snap.vram_bytes = total_vram_bytes_;
    PublishRtShadowsStatsGlobal(snap);
}

VkRtShadowsPass::OwnedBuffer VkRtShadowsPass::CreateOwnedBuffer(u64 size_bytes,
                                                                vk::BufferUsageFlags usage,
                                                                const char* debug_name) {
    OwnedBuffer out{};
    const u64 alloc_sz = std::max<u64>(size_bytes, 64ULL);
    const VkBufferCreateInfo bci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = alloc_sz,
        .usage = static_cast<VkBufferUsageFlags>(usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VmaAllocationCreateInfo aci{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .preferredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    };
    VmaAllocationInfo info{};
    const VkResult res =
        vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle, &out.alloc, &info);
    if (res != VK_SUCCESS || out.handle == VK_NULL_HANDLE) {
        return {};
    }
    out.size_bytes = alloc_sz;
    out.mapped = info.pMappedData;
    VkMemoryPropertyFlags mem_flags = 0;
    vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mem_flags);
    out.is_coherent = (mem_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    if (debug_name && debug_name[0] != '\0') {
        SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    }
    total_vram_bytes_ += alloc_sz;
    return out;
}

VkRtShadowsPass::OwnedImage VkRtShadowsPass::CreateOwnedImage(u32 width, u32 height, vk::Format fmt,
                                                              const char* debug_name,
                                                              vk::ImageUsageFlags extra_usage) {
    OwnedImage out{};
    const vk::Device dev = instance_.GetDevice();
    out.img = VideoCore::HostImage(dev, instance_.GetAllocator());
    out.img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = fmt,
        .extent = {width, height, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                 extra_usage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    out.view = Check<"create RT shadows image view">(dev.createImageViewUnique({
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    out.layout = vk::ImageLayout::eUndefined;
    out.format = fmt;
    out.aspect = vk::ImageAspectFlagBits::eColor;
    out.width = width;
    out.height = height;
    out.size_bytes = static_cast<u64>(width) * static_cast<u64>(height) * BytesPerPixel(fmt);
    if (debug_name && debug_name[0] != '\0') {
        SetObjectName(dev, vk::Image{out.img.image}, debug_name);
    }
    total_vram_bytes_ += out.size_bytes;
    return out;
}

VkRtShadowsPass::OwnedImage VkRtShadowsPass::CreateOwnedDepthDummy(const char* debug_name) {
    OwnedImage out{};
    const vk::Device dev = instance_.GetDevice();
    out.img = VideoCore::HostImage(dev, instance_.GetAllocator());
    out.img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eD32Sfloat,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    out.view = Check<"create RT shadows depth dummy view">(dev.createImageViewUnique({
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eD32Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u},
    }));
    out.layout = vk::ImageLayout::eUndefined;
    out.format = vk::Format::eD32Sfloat;
    out.aspect = vk::ImageAspectFlagBits::eDepth;
    out.width = 1u;
    out.height = 1u;
    out.size_bytes = 4ULL;
    if (debug_name && debug_name[0] != '\0') {
        SetObjectName(dev, vk::Image{out.img.image}, debug_name);
    }
    total_vram_bytes_ += out.size_bytes;
    return out;
}

void VkRtShadowsPass::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle != VK_NULL_HANDLE && b.alloc != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
        if (total_vram_bytes_ >= b.size_bytes) {
            total_vram_bytes_ -= b.size_bytes;
        } else {
            total_vram_bytes_ = 0u;
        }
    }
    b = {};
}

void VkRtShadowsPass::DestroyOwnedImageNow(OwnedImage& im) noexcept {
    im.view.reset();
    if (im.img.image != VK_NULL_HANDLE) {
        im.img = VideoCore::HostImage{};
        if (total_vram_bytes_ >= im.size_bytes) {
            total_vram_bytes_ -= im.size_bytes;
        } else {
            total_vram_bytes_ = 0u;
        }
    }
    im.layout = vk::ImageLayout::eUndefined;
    im.format = vk::Format::eUndefined;
    im.aspect = vk::ImageAspectFlagBits::eColor;
    im.width = 0u;
    im.height = 0u;
    im.size_bytes = 0u;
}

void VkRtShadowsPass::RetireImageDeferred(u64 retire_tick, OwnedImage& im) {
    if (!im.view && im.img.image == VK_NULL_HANDLE) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.image = std::move(im);
    im = {};
    deferred_items_.push_back(std::move(item));
}

void VkRtShadowsPass::RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b) {
    if (b.handle == VK_NULL_HANDLE) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.buffer = b;
    b = {};
    deferred_items_.push_back(std::move(item));
}

void VkRtShadowsPass::DrainDeferredDeletions(bool force_all) {
    while (!deferred_items_.empty()) {
        auto& front = deferred_items_.front();
        if (!force_all && !scheduler_.IsFree(front.retire_tick)) {
            break;
        }
        DestroyOwnedImageNow(front.image);
        DestroyOwnedBufferNow(front.buffer);
        deferred_items_.pop_front();
    }
}

namespace {

struct ValImgTransition {
    vk::Image image{VK_NULL_HANDLE};
    vk::ImageLayout old_layout{vk::ImageLayout::eUndefined};
    vk::ImageLayout new_layout{vk::ImageLayout::eUndefined};
    vk::PipelineStageFlags2 dst_stage{vk::PipelineStageFlagBits2::eNone};
    vk::AccessFlags2 dst_access{vk::AccessFlagBits2::eNone};
    vk::ImageAspectFlags aspect{vk::ImageAspectFlagBits::eColor};
};

void EmitImageTransitionsByValue(vk::CommandBuffer cmdbuf,
                                 std::initializer_list<ValImgTransition> specs,
                                 const vk::MemoryBarrier2* mem_bar = nullptr) {
    std::array<vk::ImageMemoryBarrier2, 16> barriers{};
    u32 count = 0u;
    for (const auto& sp : specs) {
        if (!sp.image || count >= barriers.size()) {
            continue;
        }
        vk::PipelineStageFlags2 src_stage = vk::PipelineStageFlagBits2::eTopOfPipe;
        vk::AccessFlags2 src_access = vk::AccessFlagBits2::eNone;
        if (sp.old_layout == vk::ImageLayout::eGeneral) {
            src_stage = vk::PipelineStageFlagBits2::eComputeShader;
            src_access = vk::AccessFlagBits2::eShaderStorageWrite;
        } else if (sp.old_layout == vk::ImageLayout::eShaderReadOnlyOptimal ||
                   sp.old_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eFragmentShader;
            src_access = vk::AccessFlagBits2::eNone;
        } else if (sp.old_layout == vk::ImageLayout::eTransferDstOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eClear | vk::PipelineStageFlagBits2::eTransfer;
            src_access = vk::AccessFlagBits2::eTransferWrite;
        } else if (sp.old_layout == vk::ImageLayout::eTransferSrcOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eTransfer;
            src_access = vk::AccessFlagBits2::eNone;
        }
        barriers[count++] = vk::ImageMemoryBarrier2{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = sp.dst_stage,
            .dstAccessMask = sp.dst_access,
            .oldLayout = sp.old_layout,
            .newLayout = sp.new_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sp.image,
            .subresourceRange = {sp.aspect, 0u, 1u, 0u, 1u},
        };
    }
    if (count == 0u && mem_bar == nullptr) {
        return;
    }
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = mem_bar ? 1u : 0u,
        .pMemoryBarriers = mem_bar,
        .imageMemoryBarrierCount = count,
        .pImageMemoryBarriers = count ? barriers.data() : nullptr,
    });
}

} // namespace

void VkRtShadowsPass::BatchTransitionImages(vk::CommandBuffer cmdbuf,
                                            std::initializer_list<ImageTransitionSpec> specs,
                                            const vk::MemoryBarrier2* mem_bar) {
    std::array<vk::ImageMemoryBarrier2, 16> barriers{};
    u32 count = 0u;
    for (const auto& sp : specs) {
        if (!sp.image || sp.image->img.image == VK_NULL_HANDLE || count >= barriers.size()) {
            continue;
        }
        OwnedImage& im = *sp.image;
        vk::PipelineStageFlags2 src_stage = vk::PipelineStageFlagBits2::eTopOfPipe;
        vk::AccessFlags2 src_access = vk::AccessFlagBits2::eNone;
        if (im.layout == vk::ImageLayout::eGeneral) {
            src_stage = vk::PipelineStageFlagBits2::eComputeShader;
            src_access = vk::AccessFlagBits2::eShaderStorageWrite;
        } else if (im.layout == vk::ImageLayout::eShaderReadOnlyOptimal ||
                   im.layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal) {
            // WAR execution dependency only (no redundant L2 writeback flush needed!).
            src_stage = vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eFragmentShader;
            src_access = vk::AccessFlagBits2::eNone;
        } else if (im.layout == vk::ImageLayout::eTransferDstOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eClear | vk::PipelineStageFlagBits2::eTransfer;
            src_access = vk::AccessFlagBits2::eTransferWrite;
        } else if (im.layout == vk::ImageLayout::eTransferSrcOptimal) {
            src_stage = vk::PipelineStageFlagBits2::eTransfer;
            src_access = vk::AccessFlagBits2::eNone;
        }
        barriers[count++] = vk::ImageMemoryBarrier2{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = sp.dst_stage,
            .dstAccessMask = sp.dst_access,
            .oldLayout = im.layout,
            .newLayout = sp.new_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = im.img.image,
            .subresourceRange = {im.aspect, 0u, 1u, 0u, 1u},
        };
        im.layout = sp.new_layout;
    }
    if (count == 0u && !mem_bar) {
        return;
    }
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = mem_bar ? 1u : 0u,
        .pMemoryBarriers = mem_bar,
        .imageMemoryBarrierCount = count,
        .pImageMemoryBarriers = (count > 0u) ? barriers.data() : nullptr,
    });
}

void VkRtShadowsPass::TransitionImage(vk::CommandBuffer cmdbuf, OwnedImage& im,
                                      vk::ImageLayout new_layout,
                                      vk::PipelineStageFlags2 dst_stage,
                                      vk::AccessFlags2 dst_access) {
    BatchTransitionImages(cmdbuf, {{&im, new_layout, dst_stage, dst_access}}, nullptr);
}

bool VkRtShadowsPass::EnsureFallbackSet2() {
    if (fallback_set2_ != VK_NULL_HANDLE) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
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
    fallback_tex_view_ = Check<"create RT shadows fallback Set 2 view">(dev.createImageViewUnique({
        .image = fallback_tex_img_.image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    fallback_sampler_ = Check<"create RT shadows fallback sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));
    fallback_mat_buf_ = CreateOwnedBuffer(256ULL, vk::BufferUsageFlagBits::eStorageBuffer,
                                          "RTShadows:FallbackMat");
    if (!fallback_mat_buf_.mapped) {
        return false;
    }
    std::memset(fallback_mat_buf_.mapped, 0, fallback_mat_buf_.size_bytes);
    if (!fallback_mat_buf_.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), fallback_mat_buf_.alloc, 0u,
                           fallback_mat_buf_.size_bytes);
    }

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
        const vk::ClearColorValue white{std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}};
        cmdbuf.clearColorImage(fb_img, vk::ImageLayout::eTransferDstOptimal, white, rng);
        const vk::ImageMemoryBarrier2 to_ro{
            .srcStageMask = vk::PipelineStageFlagBits2::eClear,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = fb_img,
            .subresourceRange = rng,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
    });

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
        Check<"create RT shadows fallback Set 2 DSL">(dev.createDescriptorSetLayoutUnique({
            .pNext = &bf_ci,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
    const std::array<vk::DescriptorPoolSize, 3> psizes{{
        {vk::DescriptorType::eSampledImage, 1u},
        {vk::DescriptorType::eSampler, 1u},
        {vk::DescriptorType::eStorageBuffer, 1u},
    }};
    fallback_set2_pool_ =
        Check<"create RT shadows fallback Set 2 pool">(dev.createDescriptorPoolUnique({
            .maxSets = 1u,
            .poolSizeCount = u32(psizes.size()),
            .pPoolSizes = psizes.data(),
        }));
    const vk::DescriptorSetLayout dsl_h = *fallback_set2_dsl_;
    auto sets = Check<"alloc RT shadows fallback Set 2">(dev.allocateDescriptorSets({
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
    return true;
}

bool VkRtShadowsPass::EnsureInitialized() {
    if (initialized_) {
        return true;
    }
    if (!hw_supported_) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();
    samp_point_ = Check<"create RT shadows point sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));
    samp_linear_ = Check<"create RT shadows linear sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));
    samp_shadow_ = Check<"create RT shadows CSM shadow sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .compareEnable = VK_TRUE,
        .compareOp = vk::CompareOp::eLessOrEqual,
    }));

    dummy_ssbo_ = CreateOwnedBuffer(256ULL, vk::BufferUsageFlagBits::eStorageBuffer,
                                    "RTShadows:DummySsbo");
    if (!dummy_ssbo_.mapped) {
        return false;
    }
    std::memset(dummy_ssbo_.mapped, 0, dummy_ssbo_.size_bytes);

    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        ring_[i].moon_ubo = CreateOwnedBuffer(sizeof(RtShadowsMoonUbo),
                                              vk::BufferUsageFlagBits::eUniformBuffer,
                                              "RTShadows:MoonUbo");
        ring_[i].local_ubo = CreateOwnedBuffer(sizeof(RtShadowsLocalUbo),
                                               vk::BufferUsageFlagBits::eUniformBuffer,
                                               "RTShadows:LocalUbo");
        ring_[i].denoise_ubo =
            CreateOwnedBuffer(static_cast<u64>(kDenoiseUboStride) * kDenoiseSlotsPerFrame,
                              vk::BufferUsageFlagBits::eUniformBuffer, "RTShadows:DenoiseUbo");
        if (!ring_[i].moon_ubo.mapped || !ring_[i].local_ubo.mapped ||
            !ring_[i].denoise_ubo.mapped) {
            return false;
        }
        ring_[i].timing_pool = Check<"create RT shadows timing pool">(dev.createQueryPoolUnique({
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = kQueriesPerFrame,
        }));
    }

    dummy_r32u_ = CreateOwnedImage(1u, 1u, vk::Format::eR32Uint, "RTShadows:DummyR32U");
    dummy_csm_depth_ = CreateOwnedDepthDummy("RTShadows:DummyCsmDepth");
    const vk::Image r32u_img = dummy_r32u_.img.image;
    const vk::Image csm_d_img = dummy_csm_depth_.img.image;
    dummy_r32u_.layout = vk::ImageLayout::eGeneral;
    dummy_csm_depth_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    scheduler_.EndRendering();
    scheduler_.Record([r32u_img, csm_d_img](vk::CommandBuffer cmdbuf) {
        EmitImageTransitionsByValue(
            cmdbuf,
            {
                {r32u_img, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral,
                 vk::PipelineStageFlagBits2::eComputeShader,
                 vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite},
                {csm_d_img, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                 vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite,
                 vk::ImageAspectFlagBits::eDepth},
            });
        const vk::ImageSubresourceRange drng{vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u};
        cmdbuf.clearDepthStencilImage(csm_d_img, vk::ImageLayout::eTransferDstOptimal,
                                      vk::ClearDepthStencilValue{1.0f, 0u}, drng);
        EmitImageTransitionsByValue(
            cmdbuf,
            {
                {csm_d_img, vk::ImageLayout::eTransferDstOptimal,
                 vk::ImageLayout::eShaderReadOnlyOptimal,
                 vk::PipelineStageFlagBits2::eComputeShader,
                 vk::AccessFlagBits2::eShaderSampledRead, vk::ImageAspectFlagBits::eDepth},
            });
    });

    initialized_ = true;
    return EnsurePipelines();
}

bool VkRtShadowsPass::EnsurePipelines() {
    if (pipes_ready_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    if (!has_bindless && !EnsureFallbackSet2()) {
        return false;
    }

    // Moon Set 0 (12 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 12> moon_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    moon_set0_dsl_ = Check<"create RT shadows moon DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(moon_b.size()),
        .pBindings = moon_b.data(),
    }));

    // Local Set 0 (13 bindings — compact RG8Unorm raw output, zero specular image!)
    const std::array<vk::DescriptorSetLayoutBinding, 13> local_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    local_set0_dsl_ = Check<"create RT shadows local DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(local_b.size()),
        .pBindings = local_b.data(),
    }));

    // Temporal Set 0 (13 bindings — unified Moon & Local, 16-bit RG16F history + R32Uint Gbuf + ObjectMotion)
    const std::array<vk::DescriptorSetLayoutBinding, 13> temp_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    temporal_set0_dsl_ =
        Check<"create RT shadows temporal DSL">(dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(temp_b.size()),
            .pBindings = temp_b.data(),
        }));

    // A-Trous Set 0 (6 bindings — unified scalar Moon & Local, reads R32Uint packed Gbuf)
    const std::array<vk::DescriptorSetLayoutBinding, 6> atrous_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    atrous_set0_dsl_ = Check<"create RT shadows atrous DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(atrous_b.size()),
        .pBindings = atrous_b.data(),
    }));

    // Empty Set 1 (preserves Set 0 -> Set 1 -> Set 2 contract)
    empty_set1_dsl_ = Check<"create RT shadows Set 1 empty DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = 0u,
        .pBindings = nullptr,
    }));

    // Descriptor Pool covering all 4 ring slots (10 sets/slot + 1 empty Set 1 = 41 sets)
    const std::array<vk::DescriptorPoolSize, 6> pool_sizes{{
        {vk::DescriptorType::eAccelerationStructureKHR, kFramesInFlight * 2u},
        {vk::DescriptorType::eStorageBuffer, kFramesInFlight * 9u},
        {vk::DescriptorType::eUniformBuffer, kFramesInFlight * 10u},
        {vk::DescriptorType::eSampledImage, kFramesInFlight * 39u},
        {vk::DescriptorType::eSampler, kFramesInFlight * 13u},
        {vk::DescriptorType::eStorageImage, kFramesInFlight * 14u},
    }};
    desc_pool_ = Check<"create RT shadows desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kFramesInFlight * 10u + 1u,
        .poolSizeCount = u32(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    }));

    std::vector<vk::DescriptorSetLayout> alloc_layouts;
    alloc_layouts.reserve(kFramesInFlight * 10u + 1u);
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        alloc_layouts.push_back(*moon_set0_dsl_);
        alloc_layouts.push_back(*local_set0_dsl_);
        alloc_layouts.push_back(*temporal_set0_dsl_);
        alloc_layouts.push_back(*temporal_set0_dsl_);
        for (u32 p = 0u; p < 3u; ++p) alloc_layouts.push_back(*atrous_set0_dsl_);
        for (u32 p = 0u; p < 3u; ++p) alloc_layouts.push_back(*atrous_set0_dsl_);
    }
    alloc_layouts.push_back(*empty_set1_dsl_);
    auto alloc_sets = Check<"alloc RT shadows desc sets">(dev.allocateDescriptorSets({
        .descriptorPool = *desc_pool_,
        .descriptorSetCount = u32(alloc_layouts.size()),
        .pSetLayouts = alloc_layouts.data(),
    }));
    u32 idx = 0u;
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        ring_[i].moon_set0 = alloc_sets[idx++];
        ring_[i].local_set0 = alloc_sets[idx++];
        ring_[i].temporal_moon_set0 = alloc_sets[idx++];
        ring_[i].temporal_local_set0 = alloc_sets[idx++];
        for (u32 p = 0u; p < 3u; ++p) ring_[i].atrous_moon_set0[p] = alloc_sets[idx++];
        for (u32 p = 0u; p < 3u; ++p) ring_[i].atrous_local_set0[p] = alloc_sets[idx++];
    }
    empty_set1_ = alloc_sets[idx++];

    const vk::DescriptorSetLayout set2_dsl =
        has_bindless ? bindless_->SetLayout() : *fallback_set2_dsl_;
    const std::array<vk::DescriptorSetLayout, 3> moon_ls{{*moon_set0_dsl_, *empty_set1_dsl_, set2_dsl}};
    const std::array<vk::DescriptorSetLayout, 3> local_ls{{*local_set0_dsl_, *empty_set1_dsl_, set2_dsl}};
    const vk::DescriptorSetLayout temp_l = *temporal_set0_dsl_;
    const vk::DescriptorSetLayout atrous_l = *atrous_set0_dsl_;

    moon_pipe_layout_ = Check<"create RT shadows moon layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(moon_ls.size()),
        .pSetLayouts = moon_ls.data(),
    }));
    local_pipe_layout_ = Check<"create RT shadows local layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(local_ls.size()),
        .pSetLayouts = local_ls.data(),
    }));
    temporal_pipe_layout_ =
        Check<"create RT shadows temporal layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1u,
            .pSetLayouts = &temp_l,
        }));
    atrous_pipe_layout_ = Check<"create RT shadows atrous layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &atrous_l,
    }));

    const bool capture_pipe_stats = [&] {
        const char* env = std::getenv("BB_RT_PIPELINE_STATS");
        return env && env[0] == '1' && instance_.IsPipelineExecutablePropertiesSupported();
    }();
    auto log_pipe_stats = [&](vk::Pipeline pipe, const char* name) {
        if (!capture_pipe_stats || !pipe) {
            return;
        }
        const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
        if (!d.vkGetPipelineExecutablePropertiesKHR || !d.vkGetPipelineExecutableStatisticsKHR) {
            return;
        }
        const vk::PipelineInfoKHR pi{.pipeline = pipe};
        auto execs_res = dev.getPipelineExecutablePropertiesKHR(pi);
        if (execs_res.result != vk::Result::eSuccess) {
            return;
        }
        for (u32 ei = 0u; ei < u32(execs_res.value.size()); ++ei) {
            const auto& ex = execs_res.value[ei];
            const vk::PipelineExecutableInfoKHR ei_info{.pipeline = pipe, .executableIndex = ei};
            auto stats_res = dev.getPipelineExecutableStatisticsKHR(ei_info);
            std::string line = "[RTShadows:PipeStats] " + std::string{name} + " (" +
                               std::string{ex.name.data()} + ", subgroup=" +
                               std::to_string(ex.subgroupSize) + "):";
            if (stats_res.result == vk::Result::eSuccess) {
                for (const auto& st : stats_res.value) {
                    line += " ";
                    line += st.name.data();
                    line += "=";
                    switch (st.format) {
                    case vk::PipelineExecutableStatisticFormatKHR::eBool32:
                        line += st.value.b32 ? "true" : "false";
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

    const std::span<const u32> moon_spv =
        instance_.IsOpacityMicromapSupported() ? std::span<const u32>{RT_SHADOWS_MOON_OMM2_COMP}
                                               : std::span<const u32>{RT_SHADOWS_MOON_COMP};
    moon_pipeline_ = make_cs(moon_spv, *moon_pipe_layout_, "RTShadows:Moon", &omm_spec_info);
    local_pipeline_ =
        make_cs(RT_SHADOWS_LOCAL_COMP, *local_pipe_layout_, "RTShadows:Local", &omm_spec_info);
    temporal_pipeline_ =
        make_cs(RT_SHADOWS_TEMPORAL_COMP, *temporal_pipe_layout_, "RTShadows:Temporal");
    atrous_pipeline_ = make_cs(RT_SHADOWS_ATROUS_COMP, *atrous_pipe_layout_, "RTShadows:ATrous");

    if (!moon_pipeline_ || !local_pipeline_ || !temporal_pipeline_ || !atrous_pipeline_) {
        return false;
    }

    pipes_ready_ = true;
    return true;
}

bool VkRtShadowsPass::EnsureTargets(u32 width, u32 height) {
    if (width == 0u || height == 0u) {
        return false;
    }
    if (target_w_ == width && target_h_ == height && moon_atrous_.view) {
        return true;
    }
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    RetireImageDeferred(retire_tick, moon_raw_);
    RetireImageDeferred(retire_tick, moon_hist_[0]);
    RetireImageDeferred(retire_tick, moon_hist_[1]);
    RetireImageDeferred(retire_tick, moon_meta_[0]);
    RetireImageDeferred(retire_tick, moon_meta_[1]);
    RetireImageDeferred(retire_tick, moon_atrous_);
    RetireImageDeferred(retire_tick, local_raw_);
    RetireImageDeferred(retire_tick, local_hist_[0]);
    RetireImageDeferred(retire_tick, local_hist_[1]);
    RetireImageDeferred(retire_tick, local_meta_[0]);
    RetireImageDeferred(retire_tick, local_meta_[1]);
    RetireImageDeferred(retire_tick, local_atrous_);
    RetireImageDeferred(retire_tick, gbuf_hist_[0]);
    RetireImageDeferred(retire_tick, gbuf_hist_[1]);

    // Moon + G-Buffer targets only (24 B/px; local_* 16 B/px allocated lazily in ExecuteLocalShadows).
    moon_raw_ = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:MoonRaw");
    moon_hist_[0] = CreateOwnedImage(width, height, vk::Format::eR16G16Sfloat, "RTShadows:MoonHist0");
    moon_hist_[1] = CreateOwnedImage(width, height, vk::Format::eR16G16Sfloat, "RTShadows:MoonHist1");
    moon_meta_[0] = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:MoonMeta0");
    moon_meta_[1] = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:MoonMeta1");
    moon_atrous_ = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:MoonATrous");

    gbuf_hist_[0] = CreateOwnedImage(width, height, vk::Format::eR32Uint, "RTShadows:GbufHist0");
    gbuf_hist_[1] = CreateOwnedImage(width, height, vk::Format::eR32Uint, "RTShadows:GbufHist1");

    // Pre-transition ping-pong history & meta images in ONE single batched barrier (100% by-value).
    const std::array<vk::Image, 6> init_ro_imgs{{
        moon_hist_[0].img.image,
        moon_hist_[1].img.image,
        moon_meta_[0].img.image,
        moon_meta_[1].img.image,
        gbuf_hist_[0].img.image,
        gbuf_hist_[1].img.image,
    }};
    moon_hist_[0].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    moon_hist_[1].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    moon_meta_[0].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    moon_meta_[1].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gbuf_hist_[0].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gbuf_hist_[1].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    scheduler_.EndRendering();
    scheduler_.Record([init_ro_imgs](vk::CommandBuffer cmdbuf) {
        const auto ro_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto ro_ac = vk::AccessFlagBits2::eShaderRead;
        std::array<vk::ImageMemoryBarrier2, 6> bars{};
        u32 n = 0u;
        for (vk::Image img : init_ro_imgs) {
            if (!img) continue;
            bars[n++] = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = ro_st,
                .dstAccessMask = ro_ac,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        if (n > 0u) {
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = n, .pImageMemoryBarriers = bars.data()});
        }
    });

    target_w_ = width;
    target_h_ = height;
    moon_hist_primed_ = false;
    local_hist_primed_ = false;
    gbuf_hist_primed_ = false;
    has_prev_cam_ = false;
    return true;
}

bool VkRtShadowsPass::EnsureLocalTargets(u32 width, u32 height) {
    if (width == 0u || height == 0u) {
        return false;
    }
    if (local_atrous_.view && local_atrous_.width == width && local_atrous_.height == height) {
        return true;
    }
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    RetireImageDeferred(retire_tick, local_raw_);
    RetireImageDeferred(retire_tick, local_hist_[0]);
    RetireImageDeferred(retire_tick, local_hist_[1]);
    RetireImageDeferred(retire_tick, local_meta_[0]);
    RetireImageDeferred(retire_tick, local_meta_[1]);
    RetireImageDeferred(retire_tick, local_atrous_);

    local_raw_ = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:LocalRaw");
    local_hist_[0] = CreateOwnedImage(width, height, vk::Format::eR16G16Sfloat, "RTShadows:LocalHist0");
    local_hist_[1] = CreateOwnedImage(width, height, vk::Format::eR16G16Sfloat, "RTShadows:LocalHist1");
    local_meta_[0] = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:LocalMeta0");
    local_meta_[1] = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:LocalMeta1");
    local_atrous_ = CreateOwnedImage(width, height, vk::Format::eR8G8Unorm, "RTShadows:LocalATrous");

    const std::array<vk::Image, 4> init_ro_imgs{{
        local_hist_[0].img.image,
        local_hist_[1].img.image,
        local_meta_[0].img.image,
        local_meta_[1].img.image,
    }};
    local_hist_[0].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    local_hist_[1].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    local_meta_[0].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    local_meta_[1].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    scheduler_.EndRendering();
    scheduler_.Record([init_ro_imgs](vk::CommandBuffer cmdbuf) {
        const auto ro_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto ro_ac = vk::AccessFlagBits2::eShaderRead;
        std::array<vk::ImageMemoryBarrier2, 4> bars{};
        u32 n = 0u;
        for (vk::Image img : init_ro_imgs) {
            if (!img) continue;
            bars[n++] = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = ro_st,
                .dstAccessMask = ro_ac,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        if (n > 0u) {
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = n, .pImageMemoryBarriers = bars.data()});
        }
    });
    local_hist_primed_ = false;
    return true;
}

void VkRtShadowsPass::ReleaseLocalTargets() {
    if (!local_atrous_.view && !local_raw_.view) {
        return;
    }
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    RetireImageDeferred(retire_tick, local_raw_);
    RetireImageDeferred(retire_tick, local_hist_[0]);
    RetireImageDeferred(retire_tick, local_hist_[1]);
    RetireImageDeferred(retire_tick, local_meta_[0]);
    RetireImageDeferred(retire_tick, local_meta_[1]);
    RetireImageDeferred(retire_tick, local_atrous_);
    local_hist_primed_ = false;
    local_ran_this_frame_ = false;
}

void VkRtShadowsPass::OnFrameStart() noexcept {
    if (any_ran_this_frame_) {
        if (cur_cam_captured_) {
            prev_cam_ = cur_cam_;
            has_prev_cam_ = true;
        }
        hist_curr_ = 1u - hist_curr_;
        ++frame_idx_;
    }
    moon_ran_this_frame_ = false;
    local_ran_this_frame_ = false;
    gbuf_written_this_frame_ = false;
    any_ran_this_frame_ = false;
    cur_cam_captured_ = false;
    ring_slot_selected_this_frame_ = false;
}

void VkRtShadowsPass::PollCompletedTimings() {
    if (!initialized_) {
        return;
    }
    const vk::Device dev = instance_.GetDevice();
    const double ns_to_ms = timestamp_period_ns_ * 1e-6;
    auto diff_ms = [&](u64 a, u64 b) -> float {
        return (b > a) ? float(double(b - a) * ns_to_ms) : 0.0f;
    };
    for (auto& slot : ring_) {
        if (!slot.timing_pending || !slot.timing_pool) {
            continue;
        }
        if (!scheduler_.IsFree(slot.last_used_tick)) {
            continue;
        }
        slot.timing_pending = false;
        if (slot.timing_has_moon) {
            std::array<u64, 8> q{};
            const vk::Result res = dev.getQueryPoolResults(
                *slot.timing_pool, 0u, 8u, sizeof(q), q.data(), sizeof(u64),
                vk::QueryResultFlagBits::e64);
            if (res == vk::Result::eSuccess) {
                stats_.ms_moon_prebar = diff_ms(q[0], q[1]) + diff_ms(q[2], q[3]);
                stats_.ms_moon_trace = diff_ms(q[1], q[2]);
                stats_.ms_moon_temporal = diff_ms(q[3], q[4]);
                stats_.ms_moon_at0 = diff_ms(q[4], q[5]);
                stats_.ms_moon_at1 = diff_ms(q[5], q[6]);
                stats_.ms_moon_at2 = diff_ms(q[6], q[7]);
                stats_.ms_moon_denoise = diff_ms(q[3], q[7]);
                stats_.ms_moon_total = diff_ms(q[0], q[7]);
            }
        } else {
            stats_.ms_moon_prebar = 0.0f;
            stats_.ms_moon_trace = 0.0f;
            stats_.ms_moon_temporal = 0.0f;
            stats_.ms_moon_at0 = 0.0f;
            stats_.ms_moon_at1 = 0.0f;
            stats_.ms_moon_at2 = 0.0f;
            stats_.ms_moon_denoise = 0.0f;
            stats_.ms_moon_total = 0.0f;
        }
        if (slot.timing_has_local) {
            std::array<u64, 8> q{};
            const vk::Result res = dev.getQueryPoolResults(
                *slot.timing_pool, 8u, 8u, sizeof(q), q.data(), sizeof(u64),
                vk::QueryResultFlagBits::e64);
            if (res == vk::Result::eSuccess) {
                stats_.ms_local_prebar = diff_ms(q[0], q[1]) + diff_ms(q[2], q[3]);
                stats_.ms_local_trace = diff_ms(q[1], q[2]);
                stats_.ms_local_temporal = diff_ms(q[3], q[4]);
                stats_.ms_local_at0 = diff_ms(q[4], q[5]);
                stats_.ms_local_at1 = diff_ms(q[5], q[6]);
                stats_.ms_local_at2 = diff_ms(q[6], q[7]);
                stats_.ms_local_denoise = diff_ms(q[3], q[7]);
                stats_.ms_local_total = diff_ms(q[0], q[7]);
            }
        } else {
            stats_.ms_local_prebar = 0.0f;
            stats_.ms_local_trace = 0.0f;
            stats_.ms_local_temporal = 0.0f;
            stats_.ms_local_at0 = 0.0f;
            stats_.ms_local_at1 = 0.0f;
            stats_.ms_local_at2 = 0.0f;
            stats_.ms_local_denoise = 0.0f;
            stats_.ms_local_total = 0.0f;
        }
        stats_.rt_local_lights_frame = slot.rt_local_lights;
        stats_.cubemaps_bypassed_frame = slot.cubemaps_bypassed;
    }
}

void VkRtShadowsPass::ReleaseDisabledTargets(bool wait_idle) {
    const bool has_anything = initialized_ || pipes_ready_ || !deferred_items_.empty() ||
                              total_vram_bytes_ > 0u || moon_atrous_.view || local_atrous_.view;
    if (!has_anything) {
        stats_.active = false;
        stats_.mode = 0u;
        PublishStats();
        return;
    }

    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    if (wait_idle) {
        scheduler_.Finish();
        (void)instance_.GetDevice().waitIdle();
    }

    RetireImageDeferred(retire_tick, moon_raw_);
    RetireImageDeferred(retire_tick, moon_hist_[0]);
    RetireImageDeferred(retire_tick, moon_hist_[1]);
    RetireImageDeferred(retire_tick, moon_meta_[0]);
    RetireImageDeferred(retire_tick, moon_meta_[1]);
    RetireImageDeferred(retire_tick, moon_atrous_);
    RetireImageDeferred(retire_tick, local_raw_);
    RetireImageDeferred(retire_tick, local_hist_[0]);
    RetireImageDeferred(retire_tick, local_hist_[1]);
    RetireImageDeferred(retire_tick, local_meta_[0]);
    RetireImageDeferred(retire_tick, local_meta_[1]);
    RetireImageDeferred(retire_tick, local_atrous_);
    RetireImageDeferred(retire_tick, gbuf_hist_[0]);
    RetireImageDeferred(retire_tick, gbuf_hist_[1]);
    RetireImageDeferred(retire_tick, dummy_r32u_);
    RetireImageDeferred(retire_tick, dummy_csm_depth_);
    RetireBufferDeferred(retire_tick, dummy_ssbo_);

    for (auto& slot : ring_) {
        RetireBufferDeferred(retire_tick, slot.moon_ubo);
        RetireBufferDeferred(retire_tick, slot.local_ubo);
        RetireBufferDeferred(retire_tick, slot.denoise_ubo);
        slot.timing_pending = false;
        slot.timing_has_moon = false;
        slot.timing_has_local = false;
        slot.moon_set0 = VK_NULL_HANDLE;
        slot.local_set0 = VK_NULL_HANDLE;
        slot.temporal_moon_set0 = VK_NULL_HANDLE;
        slot.temporal_local_set0 = VK_NULL_HANDLE;
        slot.atrous_moon_set0.fill(VK_NULL_HANDLE);
        slot.atrous_local_set0.fill(VK_NULL_HANDLE);
        if (wait_idle) {
            slot.timing_pool.reset();
        } else if (slot.timing_pool) {
            const vk::Device dev = instance_.GetDevice();
            const vk::QueryPool qp = slot.timing_pool.release();
            scheduler_.DeferOperation([dev, qp] { dev.destroyQueryPool(qp); });
        }
    }

    auto release_desc_and_pipes = [&] {
        moon_pipeline_.reset();
        local_pipeline_.reset();
        temporal_pipeline_.reset();
        atrous_pipeline_.reset();
        moon_pipe_layout_.reset();
        local_pipe_layout_.reset();
        temporal_pipe_layout_.reset();
        atrous_pipe_layout_.reset();
        desc_pool_.reset();
        moon_set0_dsl_.reset();
        local_set0_dsl_.reset();
        temporal_set0_dsl_.reset();
        atrous_set0_dsl_.reset();
        empty_set1_dsl_.reset();
        empty_set1_ = VK_NULL_HANDLE;
        samp_point_.reset();
        samp_linear_.reset();
        samp_shadow_.reset();
        fallback_set2_pool_.reset();
        fallback_set2_dsl_.reset();
        fallback_set2_ = VK_NULL_HANDLE;
        fallback_tex_view_.reset();
        if (fallback_tex_img_.image != VK_NULL_HANDLE) {
            fallback_tex_img_ = VideoCore::HostImage{};
            if (total_vram_bytes_ >= 4ULL) total_vram_bytes_ -= 4ULL;
            else total_vram_bytes_ = 0u;
        }
        fallback_sampler_.reset();
        DestroyOwnedBufferNow(fallback_mat_buf_);
    };

    if (wait_idle) {
        release_desc_and_pipes();
        DrainDeferredDeletions(/*force_all=*/true);
        total_vram_bytes_ = 0u;
    } else {
        const vk::Device dev = instance_.GetDevice();
        const VmaAllocator alloc = instance_.GetAllocator();
        vk::Pipeline p0 = moon_pipeline_.release();
        vk::Pipeline p1 = local_pipeline_.release();
        vk::Pipeline p2 = temporal_pipeline_.release();
        vk::Pipeline p3 = atrous_pipeline_.release();
        vk::PipelineLayout pl0 = moon_pipe_layout_.release();
        vk::PipelineLayout pl1 = local_pipe_layout_.release();
        vk::PipelineLayout pl2 = temporal_pipe_layout_.release();
        vk::PipelineLayout pl3 = atrous_pipe_layout_.release();
        vk::DescriptorPool dp = desc_pool_.release();
        vk::DescriptorSetLayout d0 = moon_set0_dsl_.release();
        vk::DescriptorSetLayout d1 = local_set0_dsl_.release();
        vk::DescriptorSetLayout d2 = temporal_set0_dsl_.release();
        vk::DescriptorSetLayout d3 = atrous_set0_dsl_.release();
        vk::DescriptorSetLayout d4 = empty_set1_dsl_.release();
        vk::Sampler sp = samp_point_.release();
        vk::Sampler sl = samp_linear_.release();
        vk::Sampler ss = samp_shadow_.release();
        vk::DescriptorPool fdp = fallback_set2_pool_.release();
        vk::DescriptorSetLayout fdsl = fallback_set2_dsl_.release();
        vk::ImageView ftv = fallback_tex_view_.release();
        VkImage fti = fallback_tex_img_.image;
        VmaAllocation fta = fallback_tex_img_.allocation;
        fallback_tex_img_.image = VK_NULL_HANDLE;
        fallback_tex_img_.allocation = VK_NULL_HANDLE;
        vk::Sampler fs = fallback_sampler_.release();
        RetireBufferDeferred(retire_tick, fallback_mat_buf_);
        empty_set1_ = VK_NULL_HANDLE;
        fallback_set2_ = VK_NULL_HANDLE;
        if (fti != VK_NULL_HANDLE && total_vram_bytes_ >= 4ULL) {
            total_vram_bytes_ -= 4ULL;
        }
        scheduler_.DeferOperation([dev, alloc, p0, p1, p2, p3, pl0, pl1, pl2, pl3, dp, d0, d1, d2,
                                   d3, d4, sp, sl, ss, fdp, fdsl, ftv, fti, fta, fs] {
            if (p0) dev.destroyPipeline(p0);
            if (p1) dev.destroyPipeline(p1);
            if (p2) dev.destroyPipeline(p2);
            if (p3) dev.destroyPipeline(p3);
            if (pl0) dev.destroyPipelineLayout(pl0);
            if (pl1) dev.destroyPipelineLayout(pl1);
            if (pl2) dev.destroyPipelineLayout(pl2);
            if (pl3) dev.destroyPipelineLayout(pl3);
            if (dp) dev.destroyDescriptorPool(dp);
            if (d0) dev.destroyDescriptorSetLayout(d0);
            if (d1) dev.destroyDescriptorSetLayout(d1);
            if (d2) dev.destroyDescriptorSetLayout(d2);
            if (d3) dev.destroyDescriptorSetLayout(d3);
            if (d4) dev.destroyDescriptorSetLayout(d4);
            if (sp) dev.destroySampler(sp);
            if (sl) dev.destroySampler(sl);
            if (ss) dev.destroySampler(ss);
            if (fdp) dev.destroyDescriptorPool(fdp);
            if (fdsl) dev.destroyDescriptorSetLayout(fdsl);
            if (ftv) dev.destroyImageView(ftv);
            if (fti && fta) vmaDestroyImage(alloc, fti, fta);
            if (fs) dev.destroySampler(fs);
        });
        DrainDeferredDeletions(/*force_all=*/false);
    }

    initialized_ = false;
    pipes_ready_ = false;
    was_active_ = false;
    target_w_ = 0u;
    target_h_ = 0u;
    moon_hist_primed_ = false;
    local_hist_primed_ = false;
    gbuf_hist_primed_ = false;
    has_prev_cam_ = false;
    moon_ran_this_frame_ = false;
    local_ran_this_frame_ = false;
    any_ran_this_frame_ = false;
    stats_ = {};
    stats_.hw_supported = hw_supported_;
    PublishStats();
}

void VkRtShadowsPass::ProcessFrameMaintenance() {
    if (!hw_supported_) {
        return;
    }
    const int mode = BbSettings::EffectiveRtShadowsMode();
    if (mode <= 0) {
        if (was_active_) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        } else if (!deferred_items_.empty()) {
            DrainDeferredDeletions(/*force_all=*/false);
            PublishStats();
        }
        return;
    }
    if (local_atrous_.view && BbSettings::EffectiveRtRestirDiMode() >= 2 &&
        BbSettings::EffectiveRtRestirDiDebugMode() != 1) {
        ReleaseLocalTargets();
    }
    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();
}

bool VkRtShadowsPass::ComputeHistoryValid(const CameraMotion::SsrCameraSnapshot& cam, u32 width,
                                          u32 height) const noexcept {
    if (!has_prev_cam_ || !prev_cam_.valid || !cam.valid || width != target_w_ ||
        height != target_h_) {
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
    return std::isfinite(pos_delta) && std::isfinite(fwd_dot) && pos_delta < 4.0f &&
           fwd_dot > 0.70f && proj_diff < 0.25f;
}

void VkRtShadowsPass::FillDenoiseUboBase(RtShadowsDenoiseUbo& ubo,
                                         const CameraMotion::SsrCameraSnapshot& cam, u32 width,
                                         u32 height, bool hist_valid, bool y_flip) const noexcept {
    ubo = {};
    std::memcpy(ubo.cur_inv_view_row0, cam.inv_view.data() + 0, 16u);
    std::memcpy(ubo.cur_inv_view_row1, cam.inv_view.data() + 4, 16u);
    std::memcpy(ubo.cur_inv_view_row2, cam.inv_view.data() + 8, 16u);
    std::memcpy(ubo.cur_proj, cam.proj.data(), 16u);
    ubo.cur_jitter[0] = cam.jitter[0] / float(std::max(width, 1u));
    ubo.cur_jitter[1] = cam.jitter[1] / float(std::max(height, 1u));
    if (hist_valid && prev_cam_.valid) {
        std::memcpy(ubo.prev_view_row0, prev_cam_.view.data() + 0, 16u);
        std::memcpy(ubo.prev_view_row1, prev_cam_.view.data() + 4, 16u);
        std::memcpy(ubo.prev_view_row2, prev_cam_.view.data() + 8, 16u);
        std::memcpy(ubo.prev_proj, prev_cam_.proj.data(), 16u);
        ubo.prev_jitter[0] = prev_cam_.jitter[0] / float(std::max(width, 1u));
        ubo.prev_jitter[1] = prev_cam_.jitter[1] / float(std::max(height, 1u));
    } else {
        std::memcpy(ubo.prev_view_row0, cam.view.data() + 0, 16u);
        std::memcpy(ubo.prev_view_row1, cam.view.data() + 4, 16u);
        std::memcpy(ubo.prev_view_row2, cam.view.data() + 8, 16u);
        std::memcpy(ubo.prev_proj, cam.proj.data(), 16u);
    }
    ubo.width = width;
    ubo.height = height;
    ubo.flags = (hist_valid ? 1u : 0u) | (y_flip ? 2u : 0u);
    ubo.max_history = 20.0f;
    ubo.phi_normal = 32.0f;
}

void VkRtShadowsPass::WriteDenoiseUboSlot(FrameRingSlot& slot, u32 sub_slot,
                                          const RtShadowsDenoiseUbo& ubo) {
    const u64 offset = static_cast<u64>(sub_slot) * kDenoiseUboStride;
    std::memcpy(static_cast<u8*>(slot.denoise_ubo.mapped) + offset, &ubo, sizeof(ubo));
    if (!slot.denoise_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.denoise_ubo.alloc, offset,
                           kDenoiseUboStride);
    }
}

bool VkRtShadowsPass::ExecuteMoonShadows(const RtShadowsMoonInputs& in) {
    const int mode = BbSettings::EffectiveRtShadowsMode();
    if (!hw_supported_ || mode <= 0 || !in.cam.valid || in.width == 0u || in.height == 0u ||
        !in.depth_view || !in.normal_view || !in.ssbo1_info.buffer || !in.ssbo2_info.buffer) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    if (!tlas || !meta_buf) {
        return false;
    }
    if (!EnsureInitialized() || !EnsureTargets(in.width, in.height)) {
        return false;
    }
    PollCompletedTimings();

    if (!ring_slot_selected_this_frame_) {
        active_ring_slot_ = ring_cursor_;
        ring_cursor_ = (ring_cursor_ + 1u) % kFramesInFlight;
        auto& chosen = ring_[active_ring_slot_];
        if (chosen.last_used_tick != 0u && !scheduler_.IsFree(chosen.last_used_tick)) {
            scheduler_.Wait(chosen.last_used_tick);
        }
        chosen.timing_has_moon = false;
        chosen.timing_has_local = false;
        chosen.rt_local_lights = 0u;
        chosen.cubemaps_bypassed = 0u;
        ring_slot_selected_this_frame_ = true;
    }

    auto& slot = ring_[active_ring_slot_];
    const auto& diag = GetRtShadowDiagEnv();
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    const bool quarter_rate = (mode == 1);
    const bool checkerboard = (mode == 2);
    const bool subrate = quarter_rate || checkerboard;
    const u32 atrous_passes = subrate ? 2u : 3u;
    const u32 cur_h = hist_curr_;
    const u32 prev_h = 1u - hist_curr_;
    const bool use_hybrid_csm = diag.moon_hybrid && bool(in.csm_atlas_view);

    // Fill Moon Trace UBO
    RtShadowsMoonUbo mubo{};
    std::memcpy(mubo.inv_view_row0, in.cam.inv_view.data() + 0, 16u);
    std::memcpy(mubo.inv_view_row1, in.cam.inv_view.data() + 4, 16u);
    std::memcpy(mubo.inv_view_row2, in.cam.inv_view.data() + 8, 16u);
    std::memcpy(mubo.cur_proj, in.cam.proj.data(), 16u);
    mubo.width = in.width;
    mubo.height = in.height;
    mubo.frame_idx = frame_idx_;
    const bool no_csm_lit_skip = BbSettings::EffectiveAlignSunMoon();
    mubo.flags = (has_bindless ? 1u : 0u) | (in.y_flip ? 2u : 0u) | 4u |
                 (checkerboard ? 32u : 0u) | ((diag.cutout_opaque || quarter_rate) ? 64u : 0u) |
                 (!diag.moon_trace ? 128u : 0u) | (use_hybrid_csm ? 256u : 0u) |
                 (no_csm_lit_skip ? 512u : 0u) | (quarter_rate ? 1024u : 0u);
    mubo.b0_dword_offset = in.b0_dword_offset;
    mubo.b1_dword_offset = in.b1_dword_offset;
    mubo.tan_half_angle = kRtShadowMoonTanHalfAngle;
    mubo.max_dist = kRtShadowMoonFadeEndM;
    mubo.cur_jitter[0] = in.cam.jitter[0] / float(in.width);
    mubo.cur_jitter[1] = in.cam.jitter[1] / float(in.height);
    mubo.csm_inv_size = 1.0f / float(std::max(in.csm_atlas_width, 512u));
    mubo.csm_dyn_mask = (in.csm_dyn_view && (in.csm_dyn_mask & 0x0Cu) != 0u)
                            ? (in.csm_dyn_mask & 0x0Cu)
                            : 0u;
    std::memcpy(slot.moon_ubo.mapped, &mubo, sizeof(mubo));
    if (!slot.moon_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.moon_ubo.alloc, 0u, sizeof(mubo));
    }

    // Fill Moon Temporal + A-Trous UBOs in sub-slots [0..3]
    const bool hist_ok =
        moon_hist_primed_ && gbuf_hist_primed_ && ComputeHistoryValid(in.cam, in.width, in.height);
    RtShadowsDenoiseUbo dubo{};
    FillDenoiseUboBase(dubo, in.cam, in.width, in.height, hist_ok, in.y_flip);
    dubo.mode = 0u;
    const bool write_gbuf = !gbuf_written_this_frame_;
    if (write_gbuf) {
        dubo.flags |= 4u;
    }
    if (quarter_rate) {
        dubo.flags |= 32u | ((frame_idx_ & 3u) << 6u);
    } else if (checkerboard) {
        dubo.flags |= 8u | ((frame_idx_ & 1u) << 4u);
    }
    if (in.obj_motion_view) {
        dubo.flags |= 256u;
    }
    WriteDenoiseUboSlot(slot, 0u, dubo);

    const std::array<u32, 3> steps = subrate ? std::array<u32, 3>{1u, 3u, 0u}
                                             : std::array<u32, 3>{1u, 2u, 4u};
    for (u32 p = 0u; p < atrous_passes; ++p) {
        dubo.step_size = steps[p];
        dubo.pass_idx = p;
        WriteDenoiseUboSlot(slot, 1u + p, dubo);
    }

    // Update Descriptor Sets for Moon pass
    const vk::Device dev = instance_.GetDevice();
    const vk::WriteDescriptorSetAccelerationStructureKHR as_write{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo mubo_bi{vk::Buffer{slot.moon_ubo.handle}, 0u,
                                           sizeof(RtShadowsMoonUbo)};
    const vk::DescriptorImageInfo depth_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo csm_atlas_ii =
        in.csm_atlas_view
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.csm_atlas_view, in.csm_atlas_layout}
            : vk::DescriptorImageInfo{VK_NULL_HANDLE, *dummy_csm_depth_.view,
                                      vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo csm_dyn_ii =
        (mubo.csm_dyn_mask != 0u && in.csm_dyn_view)
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.csm_dyn_view,
                                      vk::ImageLayout::eShaderReadOnlyOptimal}
            : csm_atlas_ii;
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo ss_ii{*samp_shadow_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const vk::DescriptorImageInfo mraw_gen{VK_NULL_HANDLE, *moon_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo mraw_ro{VK_NULL_HANDLE, *moon_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo mhist_prev_ro{VK_NULL_HANDLE, *moon_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo mhist_cur_gen{VK_NULL_HANDLE, *moon_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo mhist_cur_ro{VK_NULL_HANDLE, *moon_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo mmeta_prev_ro{VK_NULL_HANDLE, *moon_meta_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo mmeta_cur_gen{VK_NULL_HANDLE, *moon_meta_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo mmeta_cur_ro{VK_NULL_HANDLE, *moon_meta_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo matrous_gen{VK_NULL_HANDLE, *moon_atrous_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo matrous_ro{VK_NULL_HANDLE, *moon_atrous_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbuf_prev_ro{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbuf_cur_gen{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gbuf_cur_ro{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dum_r32u_gen{VK_NULL_HANDLE, *dummy_r32u_.view, vk::ImageLayout::eGeneral};

    const std::array<vk::WriteDescriptorSet, 12> moon_w{{
        {.pNext = &as_write, .dstSet = slot.moon_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
        {.dstSet = slot.moon_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &meta_bi},
        {.dstSet = slot.moon_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &mubo_bi},
        {.dstSet = slot.moon_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo1_info},
        {.dstSet = slot.moon_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo2_info},
        {.dstSet = slot.moon_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &depth_ii},
        {.dstSet = slot.moon_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
        {.dstSet = slot.moon_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.moon_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mraw_gen},
        {.dstSet = slot.moon_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &csm_atlas_ii},
        {.dstSet = slot.moon_set0, .dstBinding = 10u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &csm_dyn_ii},
        {.dstSet = slot.moon_set0, .dstBinding = 11u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &ss_ii},
    }};
    dev.updateDescriptorSets(moon_w, {});

    const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.denoise_ubo.handle}, 0u,
                                           sizeof(RtShadowsDenoiseUbo)};
    const vk::DescriptorImageInfo obj_mv_ii =
        in.obj_motion_view
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.obj_motion_view, in.obj_motion_layout}
            : gbuf_prev_ro;
    const std::array<vk::WriteDescriptorSet, 13> temp_w{{
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &tubo_bi},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mraw_ro},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mhist_prev_ro},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mmeta_prev_ro},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &depth_ii},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gbuf_prev_ro},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mhist_cur_gen},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 10u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mmeta_cur_gen},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 11u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = write_gbuf ? &gbuf_cur_gen : &dum_r32u_gen},
        {.dstSet = slot.temporal_moon_set0, .dstBinding = 12u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &obj_mv_ii},
    }};
    dev.updateDescriptorSets(temp_w, {});

    const std::array<const vk::DescriptorImageInfo*, 3> src_ii =
        (atrous_passes == 2u)
            ? std::array<const vk::DescriptorImageInfo*, 3>{{&mhist_cur_ro, &mraw_ro, &mraw_ro}}
            : std::array<const vk::DescriptorImageInfo*, 3>{{&mhist_cur_ro, &matrous_ro, &mraw_ro}};
    const std::array<const vk::DescriptorImageInfo*, 3> dst_ii =
        (atrous_passes == 2u)
            ? std::array<const vk::DescriptorImageInfo*, 3>{{&mraw_gen, &matrous_gen, &matrous_gen}}
            : std::array<const vk::DescriptorImageInfo*, 3>{{&matrous_gen, &mraw_gen, &matrous_gen}};
    for (u32 p = 0u; p < atrous_passes; ++p) {
        const vk::DescriptorBufferInfo aubo_bi{vk::Buffer{slot.denoise_ubo.handle},
                                               static_cast<u64>(1u + p) * kDenoiseUboStride,
                                               sizeof(RtShadowsDenoiseUbo)};
        const std::array<vk::WriteDescriptorSet, 6> aw{{
            {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &aubo_bi},
            {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = src_ii[p]},
            {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mmeta_cur_ro},
            {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gbuf_cur_ro},
            {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
            {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = dst_ii[p]},
        }};
        dev.updateDescriptorSets(aw, {});
    }

    const u32 gx = (in.width + 7u) / 8u;
    const u32 gy = (in.height + 7u) / 8u;
    const u32 trace_gx = subrate ? ((((in.width + 1u) / 2u) + 7u) / 8u) : gx;
    const u32 trace_gy = quarter_rate ? ((((in.height + 1u) / 2u) + 7u) / 8u) : gy;
    const std::array<vk::DescriptorSet, 3> moon_sets{{
        slot.moon_set0,
        empty_set1_,
        has_bindless ? bindless_->DescriptorSet() : fallback_set2_,
    }};
    const vk::QueryPool qp = *slot.timing_pool;
    const bool reset_qp = !slot.timing_has_local;

    scheduler_.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Shadow_VsmAndPcf);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(0x9A730E10ULL,
                   [] { return std::string{"RT:ShadowsMoon (Trace+SVGF) [VULKAN-NATIVE]"}; });
    }
    const vk::Image m_raw_img = moon_raw_.img.image;
    const vk::Image m_hist_img = moon_hist_[cur_h].img.image;
    const vk::Image m_meta_img = moon_meta_[cur_h].img.image;
    const vk::Image m_gbuf_img = write_gbuf ? gbuf_hist_[cur_h].img.image : vk::Image{};
    const vk::Image m_atr_img = moon_atrous_.img.image;
    const vk::ImageLayout m_raw_old = moon_raw_.layout;
    const vk::ImageLayout m_hist_old = moon_hist_[cur_h].layout;
    const vk::ImageLayout m_meta_old = moon_meta_[cur_h].layout;
    const vk::ImageLayout m_gbuf_old = write_gbuf ? gbuf_hist_[cur_h].layout : vk::ImageLayout::eUndefined;
    const vk::ImageLayout m_atr_old = moon_atrous_.layout;
    moon_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    moon_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    moon_meta_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (write_gbuf) {
        gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    moon_atrous_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    const vk::Pipeline moon_p = *moon_pipeline_;
    const vk::PipelineLayout moon_pl = *moon_pipe_layout_;
    const vk::Pipeline temp_p = *temporal_pipeline_;
    const vk::PipelineLayout temp_pl = *temporal_pipe_layout_;
    const vk::Pipeline atr_p = *atrous_pipeline_;
    const vk::PipelineLayout atr_pl = *atrous_pipe_layout_;

    const u64 exec_tick = scheduler_.CurrentTick();
    scheduler_.Record([gx, gy, trace_gx, trace_gy, atrous_passes, moon_sets, qp, reset_qp,
                       temp_set = slot.temporal_moon_set0, atrous_sets = slot.atrous_moon_set0,
                       m_raw_img, m_hist_img, m_meta_img, m_gbuf_img, m_atr_img, m_raw_old,
                       m_hist_old, m_meta_old, m_gbuf_old, m_atr_old, moon_p, moon_pl, temp_p,
                       temp_pl, atr_p, atr_pl](vk::CommandBuffer cmdbuf) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto cs_rw = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
        if (reset_qp) {
            cmdbuf.resetQueryPool(qp, 0u, kQueriesPerFrame);
        }
        cmdbuf.writeTimestamp2(cs_st, qp, 0u);

        // Single batched pre-trace barrier (G-Buffer/CSM visibility + moon_raw_ transition).
        const vk::MemoryBarrier2 pre_gbuf{
            .srcStageMask = vk::PipelineStageFlagBits2::eLateFragmentTests |
                            vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                             vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = cs_rd,
        };
        EmitImageTransitionsByValue(
            cmdbuf, {{m_raw_img, m_raw_old, vk::ImageLayout::eGeneral, cs_st, cs_rw}}, &pre_gbuf);

        // 1. Hybrid CSM + RT Moon Trace
        cmdbuf.writeTimestamp2(cs_st, qp, 1u);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, moon_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, moon_pl, 0u, moon_sets, {});
        cmdbuf.dispatch(trace_gx, trace_gy, 1u);
        cmdbuf.writeTimestamp2(cs_st, qp, 2u);

        // Single batched post-trace -> temporal barrier
        EmitImageTransitionsByValue(
            cmdbuf,
            {
                {m_raw_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                 cs_st, cs_rd},
                {m_hist_img, m_hist_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                {m_meta_img, m_meta_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                {m_gbuf_img, m_gbuf_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
            });

        // 2. SVGF Temporal Accumulation + Checkerboard Bilateral Reconstruction
        cmdbuf.writeTimestamp2(cs_st, qp, 3u);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, temp_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, temp_pl, 0u, temp_set, {});
        cmdbuf.dispatch(gx, gy, 1u);

        // 3. SVGF 5-Tap Rotated Contact-Hardening A-Trous
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, atr_p);
        if (atrous_passes == 2u) {
            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {m_hist_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_meta_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_gbuf_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_raw_img, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                     cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 4u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[0],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);

            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {m_raw_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_atr_img, m_atr_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 5u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[1],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);
            cmdbuf.writeTimestamp2(cs_st, qp, 6u);
            cmdbuf.writeTimestamp2(cs_st, qp, 7u);
        } else {
            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {m_hist_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_meta_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_gbuf_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_atr_img, m_atr_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 4u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[0],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);

            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {m_atr_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_raw_img, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                     cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 5u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[1],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);

            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {m_raw_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {m_atr_img, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                     cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 6u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[2],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);
            cmdbuf.writeTimestamp2(cs_st, qp, 7u);
        }

        // Make denoised Moon visibility readable by `csm_normal_shadow.frag`.
        EmitImageTransitionsByValue(
            cmdbuf,
            {{m_atr_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
              vk::PipelineStageFlagBits2::eFragmentShader, cs_rd}});
    });

    slot.last_used_tick = exec_tick;
    rt_accel_.NoteConsumerSubmitTick(exec_tick);
    slot.timing_pending = true;
    slot.timing_has_moon = true;
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    moon_hist_primed_ = true;
    if (write_gbuf) {
        gbuf_hist_primed_ = true;
        gbuf_written_this_frame_ = true;
    }
    moon_ran_this_frame_ = true;
    any_ran_this_frame_ = true;
    was_active_ = true;
    cur_cam_ = in.cam;
    cur_cam_captured_ = true;

    stats_.active = true;
    stats_.mode = static_cast<u32>(mode);
    stats_.width = in.width;
    stats_.height = in.height;
    PublishStats();
    return true;
}

bool VkRtShadowsPass::ExecuteLocalShadows(const RtShadowsLocalInputs& in,
                                          const VkClusteredLightPass& clustered) {
    const int mode = BbSettings::EffectiveRtShadowsMode();
    if (!hw_supported_ || mode <= 0 || !in.cam.valid || in.width == 0u || in.height == 0u ||
        !in.depth_view || !in.normal_view || !in.mat_view || !in.ssbo1_info.buffer ||
        !clustered.ActiveDataValidForVolFog()) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    if (!tlas || !meta_buf) {
        return false;
    }
    const u32 rt_light_cnt = clustered.ActiveRtShadowLightCount();
    if (rt_light_cnt == 0u) {
        return false;
    }
    if (!EnsureInitialized() || !EnsureTargets(in.width, in.height) ||
        !EnsureLocalTargets(in.width, in.height)) {
        return false;
    }
    PollCompletedTimings();

    if (!ring_slot_selected_this_frame_) {
        active_ring_slot_ = ring_cursor_;
        ring_cursor_ = (ring_cursor_ + 1u) % kFramesInFlight;
        auto& chosen = ring_[active_ring_slot_];
        if (chosen.last_used_tick != 0u && !scheduler_.IsFree(chosen.last_used_tick)) {
            scheduler_.Wait(chosen.last_used_tick);
        }
        chosen.timing_has_moon = false;
        chosen.timing_has_local = false;
        chosen.rt_local_lights = 0u;
        chosen.cubemaps_bypassed = 0u;
        ring_slot_selected_this_frame_ = true;
    }

    auto& slot = ring_[active_ring_slot_];
    const auto& diag = GetRtShadowDiagEnv();
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    const bool quarter_rate = (mode == 1);
    const bool checkerboard = (mode == 2);
    const bool subrate = quarter_rate || checkerboard;
    const u32 atrous_passes = subrate ? 2u : 3u;
    const u32 cur_h = hist_curr_;
    const u32 prev_h = 1u - hist_curr_;
    const ClusterDepthParams dp = clustered.ActiveDepthParams();

    // Fill Local Trace UBO
    RtShadowsLocalUbo lubo{};
    std::memcpy(lubo.inv_view_row0, in.cam.inv_view.data() + 0, 16u);
    std::memcpy(lubo.inv_view_row1, in.cam.inv_view.data() + 4, 16u);
    std::memcpy(lubo.inv_view_row2, in.cam.inv_view.data() + 8, 16u);
    lubo.width = in.width;
    lubo.height = in.height;
    lubo.frame_idx = frame_idx_;
    lubo.flags = (has_bindless ? 1u : 0u) | (in.y_flip ? 2u : 0u) |
                 (clustered.ActiveZNegForward() ? 4u : 0u) | (checkerboard ? 8u : 0u) |
                 (!diag.local_trace ? 16u : 0u) | ((diag.cutout_opaque || quarter_rate) ? 32u : 0u) |
                 (quarter_rate ? 64u : 0u);
    lubo.tiles_x = kClusterTilesX;
    lubo.tiles_y = kClusterTilesY;
    lubo.slices_z = kClusterSlicesZ;
    lubo.unsh_light_count = clustered.ActiveUnshLightCount();
    lubo.d0_dword_offset = in.d0_dword_offset;
    lubo.spot_proj_count = clustered.ActiveSpotProjCount();
    lubo.max_rays_per_pixel =
        (diag.local_max_rays_override != 0u)
            ? diag.local_max_rays_override
            : RtShadowsMaxLocalRaysPerPixel(static_cast<RtShadowsMode>(mode));
    lubo.cur_jitter_x = in.cam.jitter[0] / float(in.width);
    lubo.cur_jitter_y = in.cam.jitter[1] / float(in.height);
    lubo.z_near = dp.z_near;
    lubo.inv_log_far_over_near =
        (dp.log_far_over_near > 1e-6f) ? (1.0f / dp.log_far_over_near) : 0.0f;
    lubo.max_dist = kRtShadowMoonFadeEndM;
    std::memcpy(lubo.cur_proj, in.cam.proj.data(), 16u);
    std::memcpy(slot.local_ubo.mapped, &lubo, sizeof(lubo));
    if (!slot.local_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.local_ubo.alloc, 0u, sizeof(lubo));
    }

    // Fill Local Temporal + A-Trous UBOs in sub-slots [4..7]
    const bool hist_ok =
        local_hist_primed_ && gbuf_hist_primed_ && ComputeHistoryValid(in.cam, in.width, in.height);
    RtShadowsDenoiseUbo dubo{};
    FillDenoiseUboBase(dubo, in.cam, in.width, in.height, hist_ok, in.y_flip);
    dubo.mode = 1u;
    const bool write_gbuf = !gbuf_written_this_frame_;
    if (write_gbuf) {
        dubo.flags |= 4u;
    }
    if (quarter_rate) {
        dubo.flags |= 32u | ((frame_idx_ & 3u) << 6u);
    } else if (checkerboard) {
        dubo.flags |= 8u | ((frame_idx_ & 1u) << 4u);
    }
    if (in.obj_motion_view) {
        dubo.flags |= 256u;
    }
    WriteDenoiseUboSlot(slot, 4u, dubo);
    const std::array<u32, 3> steps = subrate ? std::array<u32, 3>{1u, 3u, 0u}
                                             : std::array<u32, 3>{1u, 2u, 4u};
    for (u32 p = 0u; p < atrous_passes; ++p) {
        dubo.step_size = steps[p];
        dubo.pass_idx = p;
        WriteDenoiseUboSlot(slot, 5u + p, dubo);
    }

    // Update Descriptor Sets for Local pass
    const vk::Device dev = instance_.GetDevice();
    const vk::WriteDescriptorSetAccelerationStructureKHR as_write{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo lubo_bi{vk::Buffer{slot.local_ubo.handle}, 0u,
                                           sizeof(RtShadowsLocalUbo)};
    const vk::DescriptorBufferInfo lights_bi{clustered.ActiveLightsBuffer(), 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo grid_bi{clustered.ActiveGridBuffer(), 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo indices_bi{clustered.ActiveIndicesBuffer(), 0u, VK_WHOLE_SIZE};
    const vk::Buffer spot_b = clustered.ActiveSpotProjBuffer()
                                  ? clustered.ActiveSpotProjBuffer()
                                  : vk::Buffer{dummy_ssbo_.handle};
    const vk::DescriptorBufferInfo spot_bi{spot_b, 0u, VK_WHOLE_SIZE};

    const vk::DescriptorImageInfo depth_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo mat_ii{VK_NULL_HANDLE, in.mat_view, in.mat_layout};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const vk::DescriptorImageInfo lraw_gen{VK_NULL_HANDLE, *local_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo lraw_ro{VK_NULL_HANDLE, *local_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo lhist_prev_ro{VK_NULL_HANDLE, *local_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo lhist_cur_gen{VK_NULL_HANDLE, *local_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo lhist_cur_ro{VK_NULL_HANDLE, *local_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo lmeta_prev_ro{VK_NULL_HANDLE, *local_meta_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo lmeta_cur_gen{VK_NULL_HANDLE, *local_meta_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo lmeta_cur_ro{VK_NULL_HANDLE, *local_meta_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo latrous_gen{VK_NULL_HANDLE, *local_atrous_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo latrous_ro{VK_NULL_HANDLE, *local_atrous_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbuf_prev_ro{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbuf_cur_gen{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gbuf_cur_ro{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dum_r32u_gen{VK_NULL_HANDLE, *dummy_r32u_.view, vk::ImageLayout::eGeneral};

    const std::array<vk::WriteDescriptorSet, 13> loc_w{{
        {.pNext = &as_write, .dstSet = slot.local_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
        {.dstSet = slot.local_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &meta_bi},
        {.dstSet = slot.local_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &lubo_bi},
        {.dstSet = slot.local_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &lights_bi},
        {.dstSet = slot.local_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &grid_bi},
        {.dstSet = slot.local_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &indices_bi},
        {.dstSet = slot.local_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &spot_bi},
        {.dstSet = slot.local_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &in.ssbo1_info},
        {.dstSet = slot.local_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &depth_ii},
        {.dstSet = slot.local_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
        {.dstSet = slot.local_set0, .dstBinding = 10u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mat_ii},
        {.dstSet = slot.local_set0, .dstBinding = 11u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.local_set0, .dstBinding = 12u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &lraw_gen},
    }};
    dev.updateDescriptorSets(loc_w, {});

    const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.denoise_ubo.handle},
                                           4u * static_cast<u64>(kDenoiseUboStride),
                                           sizeof(RtShadowsDenoiseUbo)};
    const vk::DescriptorImageInfo obj_mv_ii =
        in.obj_motion_view
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.obj_motion_view, in.obj_motion_layout}
            : gbuf_prev_ro;
    const std::array<vk::WriteDescriptorSet, 13> temp_w{{
        {.dstSet = slot.temporal_local_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &tubo_bi},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &lraw_ro},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &lhist_prev_ro},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &lmeta_prev_ro},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &depth_ii},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gbuf_prev_ro},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &lhist_cur_gen},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 10u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &lmeta_cur_gen},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 11u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = write_gbuf ? &gbuf_cur_gen : &dum_r32u_gen},
        {.dstSet = slot.temporal_local_set0, .dstBinding = 12u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &obj_mv_ii},
    }};
    dev.updateDescriptorSets(temp_w, {});

    const std::array<const vk::DescriptorImageInfo*, 3> src_ii =
        (atrous_passes == 2u)
            ? std::array<const vk::DescriptorImageInfo*, 3>{{&lhist_cur_ro, &lraw_ro, &lraw_ro}}
            : std::array<const vk::DescriptorImageInfo*, 3>{{&lhist_cur_ro, &latrous_ro, &lraw_ro}};
    const std::array<const vk::DescriptorImageInfo*, 3> dst_ii =
        (atrous_passes == 2u)
            ? std::array<const vk::DescriptorImageInfo*, 3>{{&lraw_gen, &latrous_gen, &latrous_gen}}
            : std::array<const vk::DescriptorImageInfo*, 3>{{&latrous_gen, &lraw_gen, &latrous_gen}};
    for (u32 p = 0u; p < atrous_passes; ++p) {
        const vk::DescriptorBufferInfo aubo_bi{vk::Buffer{slot.denoise_ubo.handle},
                                               static_cast<u64>(5u + p) * kDenoiseUboStride,
                                               sizeof(RtShadowsDenoiseUbo)};
        const std::array<vk::WriteDescriptorSet, 6> aw{{
            {.dstSet = slot.atrous_local_set0[p], .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &aubo_bi},
            {.dstSet = slot.atrous_local_set0[p], .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = src_ii[p]},
            {.dstSet = slot.atrous_local_set0[p], .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &lmeta_cur_ro},
            {.dstSet = slot.atrous_local_set0[p], .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gbuf_cur_ro},
            {.dstSet = slot.atrous_local_set0[p], .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
            {.dstSet = slot.atrous_local_set0[p], .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = dst_ii[p]},
        }};
        dev.updateDescriptorSets(aw, {});
    }

    const u32 gx = (in.width + 7u) / 8u;
    const u32 gy = (in.height + 7u) / 8u;
    // TRUE quarter-rate (Low) / half-width (Medium) dispatch: 0 untraced warps!
    const u32 trace_gx = subrate ? ((((in.width + 1u) / 2u) + 7u) / 8u) : gx;
    const u32 trace_gy = quarter_rate ? ((((in.height + 1u) / 2u) + 7u) / 8u) : gy;
    const std::array<vk::DescriptorSet, 3> local_sets{{
        slot.local_set0,
        empty_set1_,
        has_bindless ? bindless_->DescriptorSet() : fallback_set2_,
    }};
    const vk::QueryPool qp = *slot.timing_pool;
    const bool reset_qp = !slot.timing_has_moon;

    scheduler_.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_DirectLocalPbr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(0x9A730E11ULL,
                   [] { return std::string{"RT:ShadowsLocal (Trace+SVGF) [VULKAN-NATIVE]"}; });
    }
    const vk::Image l_raw_img = local_raw_.img.image;
    const vk::Image l_hist_img = local_hist_[cur_h].img.image;
    const vk::Image l_meta_img = local_meta_[cur_h].img.image;
    const vk::Image l_gbuf_img = write_gbuf ? gbuf_hist_[cur_h].img.image : vk::Image{};
    const vk::Image l_atr_img = local_atrous_.img.image;
    const vk::ImageLayout l_raw_old = local_raw_.layout;
    const vk::ImageLayout l_hist_old = local_hist_[cur_h].layout;
    const vk::ImageLayout l_meta_old = local_meta_[cur_h].layout;
    const vk::ImageLayout l_gbuf_old = write_gbuf ? gbuf_hist_[cur_h].layout : vk::ImageLayout::eUndefined;
    const vk::ImageLayout l_atr_old = local_atrous_.layout;
    local_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    local_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    local_meta_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (write_gbuf) {
        gbuf_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    local_atrous_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    const vk::Pipeline local_p = *local_pipeline_;
    const vk::PipelineLayout local_pl = *local_pipe_layout_;
    const vk::Pipeline temp_p = *temporal_pipeline_;
    const vk::PipelineLayout temp_pl = *temporal_pipe_layout_;
    const vk::Pipeline atr_p = *atrous_pipeline_;
    const vk::PipelineLayout atr_pl = *atrous_pipe_layout_;

    const u64 exec_tick = scheduler_.CurrentTick();
    scheduler_.Record([gx, gy, trace_gx, trace_gy, atrous_passes, local_sets, qp, reset_qp,
                       temp_set = slot.temporal_local_set0, atrous_sets = slot.atrous_local_set0,
                       l_raw_img, l_hist_img, l_meta_img, l_gbuf_img, l_atr_img, l_raw_old,
                       l_hist_old, l_meta_old, l_gbuf_old, l_atr_old, local_p, local_pl, temp_p,
                       temp_pl, atr_p, atr_pl](vk::CommandBuffer cmdbuf) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto cs_rw = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
        if (reset_qp) {
            cmdbuf.resetQueryPool(qp, 0u, kQueriesPerFrame);
        }
        cmdbuf.writeTimestamp2(cs_st, qp, 8u);

        const vk::MemoryBarrier2 pre_bar{
            .srcStageMask = cs_st | vk::PipelineStageFlagBits2::eLateFragmentTests |
                            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = cs_rw | vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                             vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = cs_rd | vk::AccessFlagBits2::eShaderStorageRead,
        };
        EmitImageTransitionsByValue(
            cmdbuf, {{l_raw_img, l_raw_old, vk::ImageLayout::eGeneral, cs_st, cs_rw}}, &pre_bar);

        // 1. Lightweight Local Point/Spot Ray-Query Trace (quarter-rate on Low, half-width on Med)
        cmdbuf.writeTimestamp2(cs_st, qp, 9u);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, local_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, local_pl, 0u, local_sets, {});
        cmdbuf.dispatch(trace_gx, trace_gy, 1u);
        cmdbuf.writeTimestamp2(cs_st, qp, 10u);

        // Single batched post-trace -> temporal barrier
        EmitImageTransitionsByValue(
            cmdbuf,
            {
                {l_raw_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                 cs_st, cs_rd},
                {l_hist_img, l_hist_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                {l_meta_img, l_meta_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                {l_gbuf_img, l_gbuf_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
            });

        // 2. SVGF Temporal Accumulation + Checkerboard Bilateral Reconstruction
        cmdbuf.writeTimestamp2(cs_st, qp, 11u);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, temp_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, temp_pl, 0u, temp_set, {});
        cmdbuf.dispatch(gx, gy, 1u);

        // 3. SVGF 5-Tap Rotated Contact-Hardening A-Trous
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, atr_p);
        if (atrous_passes == 2u) {
            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {l_hist_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_meta_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_gbuf_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_raw_img, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                     cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 12u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[0],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);

            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {l_raw_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_atr_img, l_atr_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 13u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[1],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);
            cmdbuf.writeTimestamp2(cs_st, qp, 14u);
            cmdbuf.writeTimestamp2(cs_st, qp, 15u);
        } else {
            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {l_hist_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_meta_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_gbuf_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_atr_img, l_atr_old, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 12u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[0],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);

            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {l_atr_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_raw_img, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                     cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 13u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[1],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);

            EmitImageTransitionsByValue(
                cmdbuf,
                {
                    {l_raw_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                     cs_st, cs_rd},
                    {l_atr_img, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                     cs_st, cs_rw},
                });
            cmdbuf.writeTimestamp2(cs_st, qp, 14u);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, atr_pl, 0u, atrous_sets[2],
                                      {});
            cmdbuf.dispatch(gx, gy, 1u);
            cmdbuf.writeTimestamp2(cs_st, qp, 15u);
        }

        // Make denoised Local visibility readable by `clustered_lights_shade.frag`.
        EmitImageTransitionsByValue(
            cmdbuf,
            {{l_atr_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
              vk::PipelineStageFlagBits2::eFragmentShader, cs_rd}});
    });

    slot.last_used_tick = exec_tick;
    rt_accel_.NoteConsumerSubmitTick(exec_tick);
    slot.timing_pending = true;
    slot.timing_has_local = true;
    slot.rt_local_lights = rt_light_cnt;
    slot.cubemaps_bypassed = clustered.ActiveRtCubemapsBypassed();
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    local_hist_primed_ = true;
    if (write_gbuf) {
        gbuf_hist_primed_ = true;
        gbuf_written_this_frame_ = true;
    }
    local_ran_this_frame_ = true;
    any_ran_this_frame_ = true;
    was_active_ = true;
    cur_cam_ = in.cam;
    cur_cam_captured_ = true;

    stats_.active = true;
    stats_.mode = static_cast<u32>(mode);
    stats_.width = in.width;
    stats_.height = in.height;
    stats_.rt_local_lights_frame = rt_light_cnt;
    stats_.cubemaps_bypassed_frame = clustered.ActiveRtCubemapsBypassed();
    PublishStats();
    return true;
}

vk::ImageView VkRtShadowsPass::MoonVisView() const noexcept {
    return (moon_ran_this_frame_ && moon_atrous_.view) ? *moon_atrous_.view : vk::ImageView{};
}

vk::ImageView VkRtShadowsPass::LocalVisView() const noexcept {
    return (local_ran_this_frame_ && local_atrous_.view) ? *local_atrous_.view : vk::ImageView{};
}

VkRtShadowsPass::SelfTestReport VkRtShadowsPass::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!hw_supported_) {
        rep.skipped_no_hw_rt = true;
        rep.passed = true;
        return rep;
    }

    const vk::Device dev = instance_.GetDevice();
    const VmaAllocator alloc = instance_.GetAllocator();
    const u32 kW = 32u;
    const u32 kH = 32u;

    if (!EnsureInitialized() || !EnsureTargets(kW, kH)) {
        rep.failure_reason = "EnsureInitialized / EnsureTargets failed";
        return rep;
    }

    auto make_buf = [&](u64 sz, vk::BufferUsageFlags usage, bool host) -> OwnedBuffer {
        OwnedBuffer b{};
        const VkBufferCreateInfo bci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = std::max<u64>(sz, 64ULL),
            .usage = static_cast<VkBufferUsageFlags>(usage),
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        const VmaAllocationCreateInfo aci{
            .flags = host ? (VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                             VMA_ALLOCATION_CREATE_MAPPED_BIT)
                          : 0u,
            .usage = host ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .preferredFlags = host ? VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0u,
        };
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(alloc, &bci, &aci, &b.handle, &b.alloc, &info) != VK_SUCCESS) {
            return {};
        }
        b.size_bytes = bci.size;
        b.mapped = info.pMappedData;
        VkMemoryPropertyFlags mp = 0;
        vmaGetAllocationMemoryProperties(alloc, b.alloc, &mp);
        b.is_coherent = (mp & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        return b;
    };
    auto bda = [&](const OwnedBuffer& b) -> u64 {
        return dev.getBufferAddress({.buffer = vk::Buffer{b.handle}});
    };
    auto kill_buf = [&](OwnedBuffer& b) {
        if (b.handle && b.alloc) vmaDestroyBuffer(alloc, b.handle, b.alloc);
        b = {};
    };

    struct PosVtx { float x, y, z; };
    const PosVtx verts[4] = {
        {-10.0f, 2.0f, 2.0f},
        {-0.2f, 2.0f, 2.0f},
        {-0.2f, 2.0f, 8.0f},
        {-10.0f, 2.0f, 8.0f},
    };
    const u16 idxs[6] = {0u, 1u, 2u, 0u, 2u, 3u};

    OwnedBuffer vb = make_buf(sizeof(verts),
                              vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
                                  vk::BufferUsageFlagBits::eShaderDeviceAddress,
                              true);
    OwnedBuffer ib = make_buf(sizeof(idxs),
                              vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
                                  vk::BufferUsageFlagBits::eShaderDeviceAddress,
                              true);
    OwnedBuffer meta_b = make_buf(sizeof(RtInstanceMeta), vk::BufferUsageFlagBits::eStorageBuffer, true);
    OwnedBuffer inst_b = make_buf(sizeof(VkAccelerationStructureInstanceKHR),
                                  vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
                                      vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                  true);
    // `moon_atrous_` is `R8G8Unorm` (2 bytes/px).
    OwnedBuffer rb_b = make_buf(u64(kW) * u64(kH) * 2ULL, vk::BufferUsageFlagBits::eTransferDst, true);
    if (!vb.mapped || !ib.mapped || !meta_b.mapped || !inst_b.mapped || !rb_b.mapped) {
        rep.failure_reason = "failed to allocate self-test buffers";
        return rep;
    }
    std::memcpy(vb.mapped, verts, sizeof(verts));
    std::memcpy(ib.mapped, idxs, sizeof(idxs));
    RtInstanceMeta meta{};
    meta.vb_bda = bda(vb);
    meta.ib_bda = bda(ib);
    meta.vb_stride = 12u;
    meta.max_vertex = 3u;
    meta.mask_and_alpha = 0xFFFF0001u;
    std::memcpy(meta_b.mapped, &meta, sizeof(meta));

    const vk::AccelerationStructureGeometryTrianglesDataKHR tri{
        .vertexFormat = vk::Format::eR32G32B32Sfloat,
        .vertexData = {.deviceAddress = bda(vb)},
        .vertexStride = sizeof(PosVtx),
        .maxVertex = 3u,
        .indexType = vk::IndexType::eUint16,
        .indexData = {.deviceAddress = bda(ib)},
    };
    const vk::AccelerationStructureGeometryKHR blas_geom{
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {.triangles = tri},
        .flags = vk::GeometryFlagBitsKHR::eOpaque,
    };
    vk::AccelerationStructureBuildGeometryInfoKHR blas_bi{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &blas_geom,
    };
    const u32 prim_cnt = 2u;
    const auto blas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, blas_bi, prim_cnt);
    OwnedBuffer blas_buf = make_buf(blas_sz.accelerationStructureSize,
                                    vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                        vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                    false);
    vk::AccelerationStructureKHR blas =
        Check<"create RT shadows test BLAS">(dev.createAccelerationStructureKHR({
            .buffer = vk::Buffer{blas_buf.handle},
            .size = blas_sz.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        }));
    const u64 blas_bda = dev.getAccelerationStructureAddressKHR({.accelerationStructure = blas});

    VkAccelerationStructureInstanceKHR inst{};
    inst.transform.matrix[0][0] = 1.0f;
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.instanceCustomIndex = 0u;
    inst.mask = 0x01u;
    inst.accelerationStructureReference = blas_bda;
    std::memcpy(inst_b.mapped, &inst, sizeof(inst));

    const vk::AccelerationStructureGeometryKHR tlas_geom{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {.instances = {.arrayOfPointers = VK_FALSE,
                                   .data = {.deviceAddress = bda(inst_b)}}},
    };
    vk::AccelerationStructureBuildGeometryInfoKHR tlas_bi{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &tlas_geom,
    };
    const u32 inst_cnt = 1u;
    const auto tlas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, tlas_bi, inst_cnt);
    OwnedBuffer tlas_buf = make_buf(tlas_sz.accelerationStructureSize,
                                    vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                        vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                    false);
    vk::AccelerationStructureKHR tlas =
        Check<"create RT shadows test TLAS">(dev.createAccelerationStructureKHR({
            .buffer = vk::Buffer{tlas_buf.handle},
            .size = tlas_sz.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        }));

    const u64 scratch_align = std::max<u64>(
        256ULL, instance_.GetAccelerationStructureProperties().minAccelerationStructureScratchOffsetAlignment);
    const u64 scratch_sz = std::max(blas_sz.buildScratchSize, tlas_sz.buildScratchSize) + scratch_align;
    OwnedBuffer scratch_b = make_buf(scratch_sz,
                                     vk::BufferUsageFlagBits::eStorageBuffer |
                                         vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                     false);
    const u64 scratch_bda = Common::AlignUp(bda(scratch_b), scratch_align);

    OwnedImage test_depth = CreateOwnedImage(kW, kH, vk::Format::eR32Sfloat, "RTShadows:TestDepth");
    OwnedImage test_norm = CreateOwnedImage(kW, kH, vk::Format::eR8G8B8A8Unorm, "RTShadows:TestNorm");
    total_vram_bytes_ -= (test_depth.size_bytes + test_norm.size_bytes);
    test_depth.size_bytes = 0u;
    test_norm.size_bytes = 0u;

    scheduler_.EndRendering();
    scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
        blas_bi.dstAccelerationStructure = blas;
        blas_bi.scratchData.deviceAddress = scratch_bda;
        const vk::AccelerationStructureBuildRangeInfoKHR br{.primitiveCount = prim_cnt};
        const auto* p_br = &br;
        cmdbuf.buildAccelerationStructuresKHR(1u, &blas_bi, &p_br);
        const vk::MemoryBarrier2 b2t{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b2t});

        tlas_bi.dstAccelerationStructure = tlas;
        tlas_bi.scratchData.deviceAddress = scratch_bda;
        const vk::AccelerationStructureBuildRangeInfoKHR tr{.primitiveCount = inst_cnt};
        const auto* p_tr = &tr;
        cmdbuf.buildAccelerationStructuresKHR(1u, &tlas_bi, &p_tr);
        const vk::MemoryBarrier2 t2c{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &t2c});

        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        BatchTransitionImages(
            cmdbuf,
            {
                {&test_depth, vk::ImageLayout::eTransferDstOptimal,
                 vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
                {&test_norm, vk::ImageLayout::eTransferDstOptimal,
                 vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite},
            });
        cmdbuf.clearColorImage(test_depth.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.5f, 0.0f, 0.0f, 1.0f}},
                               rng);
        cmdbuf.clearColorImage(test_norm.img.image, vk::ImageLayout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.5f, 1.0f, 0.5f, 1.0f}},
                               rng);
        BatchTransitionImages(
            cmdbuf,
            {
                {&test_depth, vk::ImageLayout::eShaderReadOnlyOptimal,
                 vk::PipelineStageFlagBits2::eComputeShader,
                 vk::AccessFlagBits2::eShaderSampledRead},
                {&test_norm, vk::ImageLayout::eShaderReadOnlyOptimal,
                 vk::PipelineStageFlagBits2::eComputeShader,
                 vk::AccessFlagBits2::eShaderSampledRead},
            });
    });
    scheduler_.Finish();

    CameraMotion::SsrCameraSnapshot cam{};
    cam.view = {1.0f, 0.0f, 0.0f, 0.0f,
                0.0f, 1.0f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f};
    cam.inv_view = cam.view;
    cam.proj = {1.0f, -1.0f, 1.0f, -2.5f};
    cam.valid = true;

    auto run_moon_pass = [&](u32 f_idx, bool cb_mode) -> std::pair<float, float> {
        auto& slot = ring_[f_idx % kFramesInFlight];
        const u32 cur_h = f_idx & 1u;
        const u32 prev_h = 1u - cur_h;
        const u32 atrous_passes = cb_mode ? 2u : 3u;
        const u32 trace_gx = cb_mode ? ((((kW + 1u) / 2u) + 7u) / 8u) : (kW / 8u);

        RtShadowsMoonUbo mubo{};
        std::memcpy(mubo.inv_view_row0, cam.inv_view.data() + 0, 16u);
        std::memcpy(mubo.inv_view_row1, cam.inv_view.data() + 4, 16u);
        std::memcpy(mubo.inv_view_row2, cam.inv_view.data() + 8, 16u);
        std::memcpy(mubo.cur_proj, cam.proj.data(), 16u);
        mubo.width = kW;
        mubo.height = kH;
        mubo.frame_idx = f_idx;
        mubo.flags = 8u | (cb_mode ? 32u : 0u);
        mubo.tan_half_angle = 0.005f;
        mubo.max_dist = 100.0f;
        mubo.override_moon_dir[0] = 0.0f;
        mubo.override_moon_dir[1] = 1.0f;
        mubo.override_moon_dir[2] = 0.0f;
        mubo.override_moon_dir[3] = 100.0f;
        std::memcpy(slot.moon_ubo.mapped, &mubo, sizeof(mubo));

        RtShadowsDenoiseUbo dubo{};
        prev_cam_ = cam;
        has_prev_cam_ = (f_idx > 0u);
        FillDenoiseUboBase(dubo, cam, kW, kH, f_idx > 0u, false);
        dubo.mode = 0u;
        dubo.flags |= 4u | (cb_mode ? (8u | ((f_idx & 1u) << 4u)) : 0u);
        WriteDenoiseUboSlot(slot, 0u, dubo);
        const std::array<u32, 3> steps = cb_mode ? std::array<u32, 3>{1u, 3u, 0u}
                                                 : std::array<u32, 3>{1u, 2u, 4u};
        for (u32 p = 0u; p < atrous_passes; ++p) {
            dubo.step_size = steps[p];
            dubo.pass_idx = p;
            WriteDenoiseUboSlot(slot, 1u + p, dubo);
        }

        const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
            .accelerationStructureCount = 1u,
            .pAccelerationStructures = &tlas,
        };
        const vk::DescriptorBufferInfo meta_bi{vk::Buffer{meta_b.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo mubo_bi{vk::Buffer{slot.moon_ubo.handle}, 0u, sizeof(mubo)};
        const vk::DescriptorBufferInfo dum_bi{vk::Buffer{dummy_ssbo_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, *test_depth.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, *test_norm.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo csm_dum_ii{VK_NULL_HANDLE, *dummy_csm_depth_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo ss_ii{*samp_shadow_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo mraw_g{VK_NULL_HANDLE, *moon_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mraw_r{VK_NULL_HANDLE, *moon_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo mh_pr{VK_NULL_HANDLE, *moon_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo mh_cg{VK_NULL_HANDLE, *moon_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mh_cr{VK_NULL_HANDLE, *moon_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo mm_pr{VK_NULL_HANDLE, *moon_meta_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo mm_cg{VK_NULL_HANDLE, *moon_meta_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mm_cr{VK_NULL_HANDLE, *moon_meta_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo ma_g{VK_NULL_HANDLE, *moon_atrous_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo ma_r{VK_NULL_HANDLE, *moon_atrous_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gb_pr{VK_NULL_HANDLE, *gbuf_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gb_cg{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo gb_cr{VK_NULL_HANDLE, *gbuf_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};

        const std::array<vk::WriteDescriptorSet, 12> mw{{
            {.pNext = &as_w, .dstSet = slot.moon_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
            {.dstSet = slot.moon_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &meta_bi},
            {.dstSet = slot.moon_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &mubo_bi},
            {.dstSet = slot.moon_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dum_bi},
            {.dstSet = slot.moon_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &dum_bi},
            {.dstSet = slot.moon_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_ii},
            {.dstSet = slot.moon_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
            {.dstSet = slot.moon_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
            {.dstSet = slot.moon_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mraw_g},
            {.dstSet = slot.moon_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &csm_dum_ii},
            {.dstSet = slot.moon_set0, .dstBinding = 10u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &csm_dum_ii},
            {.dstSet = slot.moon_set0, .dstBinding = 11u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &ss_ii},
        }};
        dev.updateDescriptorSets(mw, {});

        const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.denoise_ubo.handle}, 0u, sizeof(dubo)};
        const std::array<vk::WriteDescriptorSet, 13> tw{{
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &tubo_bi},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mraw_r},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mh_pr},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mm_pr},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_ii},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gb_pr},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 9u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mh_cg},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 10u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mm_cg},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 11u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &gb_cg},
            {.dstSet = slot.temporal_moon_set0, .dstBinding = 12u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gb_pr},
        }};
        dev.updateDescriptorSets(tw, {});

        const std::array<const vk::DescriptorImageInfo*, 3> s_ii =
            (atrous_passes == 2u)
                ? std::array<const vk::DescriptorImageInfo*, 3>{{&mh_cr, &mraw_r, &mraw_r}}
                : std::array<const vk::DescriptorImageInfo*, 3>{{&mh_cr, &ma_r, &mraw_r}};
        const std::array<const vk::DescriptorImageInfo*, 3> d_ii =
            (atrous_passes == 2u)
                ? std::array<const vk::DescriptorImageInfo*, 3>{{&mraw_g, &ma_g, &ma_g}}
                : std::array<const vk::DescriptorImageInfo*, 3>{{&ma_g, &mraw_g, &ma_g}};
        for (u32 p = 0u; p < atrous_passes; ++p) {
            const vk::DescriptorBufferInfo aubo_bi{vk::Buffer{slot.denoise_ubo.handle},
                                                   static_cast<u64>(1u + p) * kDenoiseUboStride,
                                                   sizeof(dubo)};
            const std::array<vk::WriteDescriptorSet, 6> aw{{
                {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &aubo_bi},
                {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = s_ii[p]},
                {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mm_cr},
                {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gb_cr},
                {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
                {.dstSet = slot.atrous_moon_set0[p], .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = d_ii[p]},
            }};
            dev.updateDescriptorSets(aw, {});
        }

        const bool has_bl = (bindless_ != nullptr && bindless_->IsAvailable());
        const std::array<vk::DescriptorSet, 3> sets012{{
            slot.moon_set0,
            empty_set1_,
            has_bl ? bindless_->DescriptorSet() : fallback_set2_,
        }};
        scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
            const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
            const auto cs_rw = vk::AccessFlagBits2::eShaderStorageWrite;
            const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
            TransitionImage(cmdbuf, moon_raw_, vk::ImageLayout::eGeneral, cs_st, cs_rw);
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *moon_pipeline_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *moon_pipe_layout_, 0u,
                                      sets012, {});
            cmdbuf.dispatch(trace_gx, kH / 8u, 1u);

            BatchTransitionImages(
                cmdbuf,
                {
                    {&moon_raw_, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                    {&moon_hist_[cur_h], vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    {&moon_meta_[cur_h], vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    {&gbuf_hist_[cur_h], vk::ImageLayout::eGeneral, cs_st, cs_rw},
                });
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *temporal_pipeline_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *temporal_pipe_layout_, 0u,
                                      slot.temporal_moon_set0, {});
            cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);

            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *atrous_pipeline_);
            if (atrous_passes == 2u) {
                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&moon_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_meta_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&gbuf_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_raw_, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    });
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u,
                                          slot.atrous_moon_set0[0], {});
                cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);

                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&moon_raw_, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_atrous_, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    });
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u,
                                          slot.atrous_moon_set0[1], {});
                cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);
            } else {
                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&moon_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_meta_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&gbuf_hist_[cur_h], vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_atrous_, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    });
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u,
                                          slot.atrous_moon_set0[0], {});
                cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);

                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&moon_atrous_, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_raw_, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    });
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u,
                                          slot.atrous_moon_set0[1], {});
                cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);

                BatchTransitionImages(
                    cmdbuf,
                    {
                        {&moon_raw_, vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd},
                        {&moon_atrous_, vk::ImageLayout::eGeneral, cs_st, cs_rw},
                    });
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *atrous_pipe_layout_, 0u,
                                          slot.atrous_moon_set0[2], {});
                cmdbuf.dispatch(kW / 8u, kH / 8u, 1u);
            }

            TransitionImage(cmdbuf, moon_atrous_, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
            const vk::BufferImageCopy reg{
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                .imageExtent = {kW, kH, 1u},
            };
            cmdbuf.copyImageToBuffer(moon_atrous_.img.image, vk::ImageLayout::eTransferSrcOptimal,
                                     vk::Buffer{rb_b.handle}, reg);
        });
        scheduler_.Finish();
        if (!rb_b.is_coherent) {
            vmaInvalidateAllocation(alloc, rb_b.alloc, 0u, rb_b.size_bytes);
        }
        const auto* rg8 = reinterpret_cast<const u8*>(rb_b.mapped);
        const u32 occ_idx = (16u * kW + 4u) * 2u;
        const u32 lit_idx = (16u * kW + 27u) * 2u;
        return {float(rg8[occ_idx]) / 255.0f, float(rg8[lit_idx]) / 255.0f};
    };

    const auto [occ0, lit0] = run_moon_pass(0u, /*cb_mode=*/false);
    const auto [occ1, lit1] = run_moon_pass(1u, /*cb_mode=*/false);
    const auto [occ2, lit2] = run_moon_pass(2u, /*cb_mode=*/true);
    rep.occluded_vis = occ0;
    rep.lit_vis = lit0;
    rep.temporal_occluded_vis = occ2;
    rep.vram_while_active_bytes = total_vram_bytes_;

    DestroyOwnedImageNow(test_depth);
    DestroyOwnedImageNow(test_norm);
    dev.destroyAccelerationStructureKHR(tlas);
    dev.destroyAccelerationStructureKHR(blas);
    kill_buf(scratch_b);
    kill_buf(tlas_buf);
    kill_buf(blas_buf);
    kill_buf(rb_b);
    kill_buf(inst_b);
    kill_buf(meta_b);
    kill_buf(ib);
    kill_buf(vb);

    ReleaseDisabledTargets(/*wait_idle=*/true);
    rep.vram_after_release_bytes = total_vram_bytes_;

    if (!(occ0 < 0.05f && lit0 > 0.95f && occ1 < 0.05f && lit1 > 0.95f &&
          occ2 < 0.05f && lit2 > 0.95f)) {
        rep.failure_reason = "RT Moon shadow vis mismatch (occ0=" + std::to_string(occ0) +
                             ", lit0=" + std::to_string(lit0) + ", occ1=" + std::to_string(occ1) +
                             ", lit1=" + std::to_string(lit1) + ", cb_occ2=" + std::to_string(occ2) +
                             ", cb_lit2=" + std::to_string(lit2) + ")";
        return rep;
    }
    // Verify 24 B/px Moon+Gbuf lazy target budget (`local_*` stays 0 B until ExecuteLocalShadows!).
    const u64 expected_img_bytes = u64(kW) * u64(kH) * kRtShadowMoonTargetBytesPerPixel;
    if (rep.vram_while_active_bytes < expected_img_bytes ||
        rep.vram_while_active_bytes > expected_img_bytes + 16384ULL ||
        rep.vram_after_release_bytes != 0u) {
        rep.failure_reason = "VRAM accounting mismatch (active=" +
                             std::to_string(rep.vram_while_active_bytes) +
                             ", expected_imgs=" + std::to_string(expected_img_bytes) +
                             ", after=" + std::to_string(rep.vram_after_release_bytes) + ")";
        return rep;
    }
    rep.passed = true;
    return rep;
}

} // namespace Vulkan

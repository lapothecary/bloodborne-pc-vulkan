// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Standalone & Fused Hardware RTAO (`ps_c45c51cb` -> native
// `R8Unorm [r13+0xc0]`) + Pure Additive Hardware RT-GI (`ps_32e47788`, `VK_KHR_ray_query`).
#include "render/vk_rt_gi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/rt_gi_atrous_comp.h"
#include "bbgpu/shaders/rt_gi_composite_frag.h"
#include "bbgpu/shaders/rt_gi_debug_blit_frag.h"
#include "bbgpu/shaders/rt_gi_rad_spd_comp.h"
#include "bbgpu/shaders/rt_gi_temporal_comp.h"
#include "bbgpu/shaders/rt_gi_trace_comp.h"
#include "bbgpu/shaders/rt_rtao_atrous_comp.h"
#include "bbgpu/shaders/rt_rtao_temporal_comp.h"
#include "bbgpu/shaders/rt_rtao_trace_comp.h"
#include "common/logging/log.h"
#include "render/clustered_light_types.h"
#include "render/pipeline_cache.h"
#include "render/rt_accel_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include <fmt/format.h>
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

namespace {

std::mutex g_rt_gi_stats_mtx;
RtGiStatsSnapshot g_rt_gi_stats{};

const RtGiDiagEnv& GetRtGiDiagEnv() noexcept {
    static const RtGiDiagEnv kEnv = []() {
        const RtGiDiagEnv e = ParseRtGiDiagEnvFromStrings(
            std::getenv("BB_RT_GI_TRACE"), std::getenv("BB_RT_GI_TEMPORAL"),
            std::getenv("BB_RT_GI_ATROUS"), std::getenv("BB_RT_GI_AO_DARKEN"),
            std::getenv("BB_RT_GI_PIPELINE_STATS"));
        if (!e.trace_enabled || !e.temporal_enabled || !e.atrous_enabled || !e.ao_darken_enabled ||
            e.pipeline_stats) {
            std::printf("[RTGI:DiagEnv] trace=%d temp=%d atrous=%d ao_darken=%d pipe_stats=%d\n",
                        e.trace_enabled ? 1 : 0, e.temporal_enabled ? 1 : 0,
                        e.atrous_enabled ? 1 : 0, e.ao_darken_enabled ? 1 : 0,
                        e.pipeline_stats ? 1 : 0);
            std::fflush(stdout);
        }
        return e;
    }();
    return kEnv;
}

void PublishGlobalRtGiStats(const RtGiStatsSnapshot& snap) noexcept {
    std::scoped_lock lk(g_rt_gi_stats_mtx);
    g_rt_gi_stats = snap;
}

vk::UniqueShaderModule CreateShaderMod(vk::Device dev, const u32* words, size_t byte_size) {
    return Check<"create RT GI shader module">(dev.createShaderModuleUnique({
        .codeSize = byte_size,
        .pCode = words,
    }));
}

u32 FormatBpp(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR8Uint:
    case vk::Format::eR8Unorm:
        return 1u;
    case vk::Format::eR16Unorm:
    case vk::Format::eR16Sfloat:
        return 2u;
    case vk::Format::eR16G16Sfloat:
    case vk::Format::eB10G11R11UfloatPack32:
    case vk::Format::eR32Uint:
    case vk::Format::eR32Sfloat:
    case vk::Format::eR8G8B8A8Unorm:
        return 4u;
    case vk::Format::eR32G32Uint:
    case vk::Format::eR16G16B16A16Sfloat:
        return 8u;
    default:
        return 4u;
    }
}

void MulViewMat3x4(const float A[12], const float B[12], float out[12]) noexcept {
    for (u32 r = 0u; r < 3u; ++r) {
        const float a0 = A[r * 4u + 0u];
        const float a1 = A[r * 4u + 1u];
        const float a2 = A[r * 4u + 2u];
        const float a3 = A[r * 4u + 3u];
        out[r * 4u + 0u] = a0 * B[0] + a1 * B[4] + a2 * B[8];
        out[r * 4u + 1u] = a0 * B[1] + a1 * B[5] + a2 * B[9];
        out[r * 4u + 2u] = a0 * B[2] + a1 * B[6] + a2 * B[10];
        out[r * 4u + 3u] = a0 * B[3] + a1 * B[7] + a2 * B[11] + a3;
    }
}

vk::ImageMemoryBarrier2 MakeImgBarrier(vk::Image img, vk::ImageSubresourceRange rng,
                                       vk::ImageLayout old_l, vk::ImageLayout new_l,
                                       vk::PipelineStageFlags2 dst_st,
                                       vk::AccessFlags2 dst_ac) noexcept {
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
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = rng,
    };
}

} // namespace

VkRtGiPass::VkRtGiPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                       VkRtAccelManager& rt_accel, BindlessRegistry* bindless,
                       PipelineCache* pipeline_cache)
    : instance_(instance), scheduler_(scheduler), runtime_(runtime), rt_accel_(rt_accel),
      bindless_(bindless), pipeline_cache_(pipeline_cache) {
    hw_supported_ = instance_.IsRayTracingSupported() && rt_accel_.IsHardwareSupported();
    stats_.hw_supported = hw_supported_;
    PublishStats();
}

VkRtGiPass::~VkRtGiPass() {
    ReleaseDisabledTargets(/*wait_idle=*/true);
}

RtGiStatsSnapshot VkRtGiPass::SnapshotStatsGlobal() noexcept {
    std::scoped_lock lk(g_rt_gi_stats_mtx);
    return g_rt_gi_stats;
}

void VkRtGiPass::PublishStats() const noexcept {
    RtGiStatsSnapshot snap = stats_;
    snap.hw_supported = hw_supported_;
    snap.vram_bytes = total_vram_bytes_;
    PublishGlobalRtGiStats(snap);
}

void VkRtGiPass::OnFrameStart() noexcept {
    if (cur_frame_cam_captured_) {
        prev_cam_ = cur_frame_cam_;
        has_prev_cam_ = true;
        cur_frame_cam_captured_ = false;
    }
    ran_this_frame_ = false;
    rtao_ran_this_frame_ = false;
    rtao_fused_this_frame_ = false;
    rtao_fused_mode_ = 0;
    frame_step_begun_ = false;
    last_depth_view_ = VK_NULL_HANDLE;
    last_rtao_depth_view_ = VK_NULL_HANDLE;
}

void VkRtGiPass::BeginFrameStep(u32 width, u32 height) noexcept {
    if (frame_step_begun_) {
        return;
    }
    frame_step_begun_ = true;
    ++frame_idx_;
    (void)width;
    (void)height;
}

VkRtGiPass::OwnedBuffer VkRtGiPass::CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                      const char* debug_name, bool host_visible) {
    OwnedBuffer out{};
    const u64 aligned_sz = std::max<u64>((size_bytes + 15ull) & ~15ull, 16ull);
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = aligned_sz;
    bci.usage = static_cast<VkBufferUsageFlags>(usage);
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (host_visible) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocationInfo ainfo{};
    const VkResult res = vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle,
                                         &out.alloc, &ainfo);
    if (res != VK_SUCCESS || !out.handle || !out.alloc) {
        LOG_ERROR(Render_Vulkan, "[RTGI] vmaCreateBuffer({}) failed ({})", debug_name, int(res));
        return {};
    }
    out.size_bytes = aligned_sz;
    out.mapped = ainfo.pMappedData;
    if (host_visible) {
        VkMemoryPropertyFlags mflags = 0;
        vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mflags);
        out.is_coherent = (mflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    total_vram_bytes_ += aligned_sz;
    SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    return out;
}

VkRtGiPass::OwnedImage VkRtGiPass::CreateOwnedImage(u32 width, u32 height, u32 mips, vk::Format fmt,
                                                    const char* debug_name,
                                                    vk::ImageUsageFlags extra_usage) {
    OwnedImage out{};
    const u32 w = std::max(width, 1u);
    const u32 h = std::max(height, 1u);
    const u32 m = std::clamp(mips, 1u, kPyramidMips);
    const vk::ImageCreateInfo ci{
        .imageType = vk::ImageType::e2D,
        .format = fmt,
        .extent = {w, h, 1u},
        .mipLevels = m,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                 vk::ImageUsageFlagBits::eTransferDst | extra_usage,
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
    out.view = Check<"create RT GI image view">(dev.createImageViewUnique({
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, m, 0u, 1u},
    }));
    for (u32 i = 0u; i < m; ++i) {
        out.mip_views[i] = Check<"create RT GI mip view">(dev.createImageViewUnique({
            .image = out.img.image,
            .viewType = vk::ImageViewType::e2D,
            .format = fmt,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, i, 1u, 0u, 1u},
        }));
    }
    u64 bytes = 0u;
    u32 mw = w;
    u32 mh = h;
    const u32 bpp = FormatBpp(fmt);
    for (u32 i = 0u; i < m; ++i) {
        bytes += u64(mw) * u64(mh) * u64(bpp);
        mw = std::max(mw >> 1u, 1u);
        mh = std::max(mh >> 1u, 1u);
    }
    out.layout = vk::ImageLayout::eUndefined;
    out.format = fmt;
    out.width = w;
    out.height = h;
    out.mip_levels = m;
    out.size_bytes = bytes;
    total_vram_bytes_ += bytes;
    return out;
}

void VkRtGiPass::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle && b.alloc) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
        total_vram_bytes_ = (total_vram_bytes_ >= b.size_bytes) ? (total_vram_bytes_ - b.size_bytes) : 0u;
    }
    b = {};
}

void VkRtGiPass::DestroyOwnedImageNow(OwnedImage& im) noexcept {
    for (auto& mv : im.mip_views) {
        mv.reset();
    }
    im.view.reset();
    if (im.img.image) {
        im.img.Destroy();
        im.img = VideoCore::HostImage{};
        total_vram_bytes_ = (total_vram_bytes_ >= im.size_bytes) ? (total_vram_bytes_ - im.size_bytes) : 0u;
    }
    im = {};
}

void VkRtGiPass::RetireImageDeferred(u64 retire_tick, OwnedImage& im) {
    if (!im.img.image && !im.view) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.image = std::move(im);
    im = {};
    deferred_free_.push_back(std::move(item));
}

void VkRtGiPass::RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b) {
    if (!b.handle) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.buffer = b;
    b = {};
    deferred_free_.push_back(std::move(item));
}

void VkRtGiPass::DrainDeferredDeletions(bool force_all) {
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

bool VkRtGiPass::EnsureFallbackResources() {
    const bool has_bindless = bindless_ && bindless_->IsAvailable() && bindless_->SetLayout();
    if (dummy_ssbo_.handle && dummy_meta_buf_.handle && fallback_tex_view_ &&
        dummy_rg32ui_ro_.view && dummy_rg32ui_rw_.view && dummy_r8ui_ro_.view &&
        dummy_r16f_ro_.view && (has_bindless || fallback_set2_)) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    if (!dummy_ssbo_.handle) {
        dummy_ssbo_ = CreateOwnedBuffer(65536u, vk::BufferUsageFlagBits::eStorageBuffer,
                                        "RTGI:DummySSBO", /*host_visible=*/true);
        if (!dummy_ssbo_.mapped) {
            return false;
        }
        std::memset(dummy_ssbo_.mapped, 0, dummy_ssbo_.size_bytes);
        if (!dummy_ssbo_.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), dummy_ssbo_.alloc, 0u,
                               dummy_ssbo_.size_bytes);
        }
    }
    if (!dummy_meta_buf_.handle) {
        dummy_meta_buf_ = CreateOwnedBuffer(sizeof(RtInstanceMeta) * 4u,
                                            vk::BufferUsageFlagBits::eStorageBuffer,
                                            "RTGI:DummyMeta", /*host_visible=*/true);
        if (!dummy_meta_buf_.mapped) {
            return false;
        }
        std::memset(dummy_meta_buf_.mapped, 0, dummy_meta_buf_.size_bytes);
        if (!dummy_meta_buf_.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), dummy_meta_buf_.alloc, 0u,
                               dummy_meta_buf_.size_bytes);
        }
    }

    auto init_1x1_owned = [&](OwnedImage& dst, vk::Format fmt, const char* name,
                              vk::ImageLayout final_layout, vk::ClearColorValue clr) -> bool {
        if (dst.view) {
            return true;
        }
        dst = CreateOwnedImage(1u, 1u, 1u, fmt, name);
        if (!dst.view) {
            return false;
        }
        dst.layout = final_layout;
        const vk::Image im = dst.img.image;
        scheduler_.Record([im, final_layout, clr](vk::CommandBuffer cmd) {
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageMemoryBarrier2 b0{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eClear,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = im,
                .subresourceRange = rng,
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b0});
            cmd.clearColorImage(im, vk::ImageLayout::eTransferDstOptimal, clr, rng);
            const vk::ImageMemoryBarrier2 b1{
                .srcStageMask = vk::PipelineStageFlagBits2::eClear,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = (final_layout == vk::ImageLayout::eGeneral)
                                     ? (vk::AccessFlagBits2::eShaderStorageWrite |
                                        vk::AccessFlagBits2::eShaderStorageRead)
                                     : vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = final_layout,
                .image = im,
                .subresourceRange = rng,
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b1});
        });
        return true;
    };

    vk::ClearColorValue clr_u0{};
    clr_u0.uint32 = {{0u, 0u, 0u, 0u}};
    const vk::ClearColorValue clr_f1{std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}};
    if (!init_1x1_owned(dummy_rg32ui_ro_, vk::Format::eR32G32Uint, "RTGI:DummyHitRo",
                        vk::ImageLayout::eShaderReadOnlyOptimal, clr_u0) ||
        !init_1x1_owned(dummy_rg32ui_rw_, vk::Format::eR32G32Uint, "RTGI:DummyHitRw",
                        vk::ImageLayout::eGeneral, clr_u0) ||
        !init_1x1_owned(dummy_r8ui_ro_, vk::Format::eR8Uint, "RTGI:DummySrcRo",
                        vk::ImageLayout::eShaderReadOnlyOptimal, clr_u0) ||
        !init_1x1_owned(dummy_r16f_ro_, vk::Format::eR16Sfloat, "RTGI:DummyAoRo",
                        vk::ImageLayout::eShaderReadOnlyOptimal, clr_f1)) {
        return false;
    }

    if (!fallback_tex_img_.image) {
        const vk::ImageCreateInfo ci{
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
        };
        fallback_tex_img_ = VideoCore::HostImage(dev, instance_.GetAllocator());
        fallback_tex_img_.Create(ci);
        if (!fallback_tex_img_.image) {
            return false;
        }
        SetObjectName(dev, fallback_tex_img_.image, "RTGI:Fallback1x1");
        fallback_tex_view_ = Check<"create RT GI fallback tex view">(dev.createImageViewUnique({
            .image = fallback_tex_img_.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        }));
        const vk::Image fimg = fallback_tex_img_.image;
        scheduler_.Record([fimg](vk::CommandBuffer cmdbuf) {
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageMemoryBarrier2 to_dst{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eClear,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = fimg,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_dst});
            const vk::ClearColorValue clr{std::array<float, 4>{0.25f, 0.25f, 0.25f, 1.0f}};
            cmdbuf.clearColorImage(fimg, vk::ImageLayout::eTransferDstOptimal, clr, rng);
            const vk::ImageMemoryBarrier2 to_ro{
                .srcStageMask = vk::PipelineStageFlagBits2::eClear,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = fimg,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
        });
    }

    if (has_bindless) {
        return true;
    }

    if (!fallback_set2_dsl_) {
        const std::array<vk::DescriptorSetLayoutBinding, 3> b{{
            {0u, vk::DescriptorType::eSampledImage, 1u,
             vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment},
            {1u, vk::DescriptorType::eSampler, 4u,
             vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment},
            {2u, vk::DescriptorType::eStorageBuffer, 1u,
             vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eFragment},
        }};
        const std::array<vk::DescriptorBindingFlags, 3> bflags{{
            vk::DescriptorBindingFlagBits::ePartiallyBound,
            vk::DescriptorBindingFlagBits::ePartiallyBound,
            {},
        }};
        const vk::DescriptorSetLayoutBindingFlagsCreateInfo bfci{
            .bindingCount = u32(bflags.size()),
            .pBindingFlags = bflags.data(),
        };
        fallback_set2_dsl_ = Check<"create RT GI fallback Set 2 DSL">(
            dev.createDescriptorSetLayoutUnique({
                .pNext = &bfci,
                .bindingCount = u32(b.size()),
                .pBindings = b.data(),
            }));
    }
    if (!fallback_set2_pool_) {
        const std::array<vk::DescriptorPoolSize, 3> ps{{
            {vk::DescriptorType::eSampledImage, 4u},
            {vk::DescriptorType::eSampler, 8u},
            {vk::DescriptorType::eStorageBuffer, 4u},
        }};
        fallback_set2_pool_ = Check<"create RT GI fallback Set 2 pool">(
            dev.createDescriptorPoolUnique({
                .maxSets = 2u,
                .poolSizeCount = u32(ps.size()),
                .pPoolSizes = ps.data(),
            }));
    }
    if (!fallback_set2_) {
        const vk::DescriptorSetLayout dsl = *fallback_set2_dsl_;
        fallback_set2_ = Check<"alloc RT GI fallback Set 2">(dev.allocateDescriptorSets({
            .descriptorPool = *fallback_set2_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &dsl,
        }))[0];
        const vk::DescriptorImageInfo ti{VK_NULL_HANDLE, *fallback_tex_view_,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
        const std::array<vk::DescriptorImageInfo, 4> si{{
            {*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined},
            {*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined},
            {*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined},
            {*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined},
        }};
        const vk::DescriptorBufferInfo bi{vk::Buffer{dummy_ssbo_.handle}, 0u, VK_WHOLE_SIZE};
        const std::array<vk::WriteDescriptorSet, 3> ws{{
            {.dstSet = fallback_set2_, .dstBinding = 0u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ti},
            {.dstSet = fallback_set2_, .dstBinding = 1u, .descriptorCount = 4u,
             .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = si.data()},
            {.dstSet = fallback_set2_, .dstBinding = 2u, .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &bi},
        }};
        dev.updateDescriptorSets(ws, {});
    }
    return true;
}

bool VkRtGiPass::EnsureInitialized() {
    if (initialized_) {
        return true;
    }
    if (init_failed_ || !hw_supported_) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();
    if (!samp_point_) {
        samp_point_ = Check<"create RT GI point sampler">(dev.createSamplerUnique({
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = 12.0f,
        }));
    }
    if (!samp_linear_) {
        samp_linear_ = Check<"create RT GI linear sampler">(dev.createSamplerUnique({
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = 12.0f,
        }));
    }

    if (!EnsureFallbackResources()) {
        init_failed_ = true;
        return false;
    }
    if (!EnsurePipelines()) {
        init_failed_ = true;
        return false;
    }

    // Descriptor pool sized generously for 4 in-flight frames x 13 sets/frame (8 GI + 5 RTAO) + Set 1.
    const std::array<vk::DescriptorPoolSize, 6> psizes{{
        {vk::DescriptorType::eAccelerationStructureKHR, kFramesInFlight * 4u},
        {vk::DescriptorType::eUniformBuffer, kFramesInFlight * 16u},
        {vk::DescriptorType::eStorageBuffer, kFramesInFlight * 16u},
        {vk::DescriptorType::eSampledImage, kFramesInFlight * 80u},
        {vk::DescriptorType::eStorageImage, kFramesInFlight * 36u},
        {vk::DescriptorType::eSampler, kFramesInFlight * 32u},
    }};
    desc_pool_ = Check<"create RT GI desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kFramesInFlight * 14u + 4u,
        .poolSizeCount = u32(psizes.size()),
        .pPoolSizes = psizes.data(),
    }));

    const vk::DescriptorSetLayout empty_dsl = *empty_set1_dsl_;
    empty_set1_ = Check<"alloc RT GI empty Set 1">(dev.allocateDescriptorSets({
        .descriptorPool = *desc_pool_,
        .descriptorSetCount = 1u,
        .pSetLayouts = &empty_dsl,
    }))[0];

    const std::array<vk::DescriptorSetLayout, 13> per_frame_dsls{{
        *rad_set0_dsl_,
        *trace_set0_dsl_,
        *temporal_set0_dsl_,
        *atrous_set0_dsl_,
        *atrous_set0_dsl_,
        *atrous_set0_dsl_,
        *comp_set0_dsl_,
        *debug_set0_dsl_,
        *rtao_trace_set0_dsl_,
        *rtao_temporal_set0_dsl_,
        *rtao_atrous_set0_dsl_,
        *rtao_atrous_set0_dsl_,
        *rtao_atrous_set0_dsl_,
    }};
    const bool has_ts = instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod > 0.0f;
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        auto& slot = ring_[i];
        slot.trace_ubo = CreateOwnedBuffer(sizeof(RtGiTraceUbo),
                                           vk::BufferUsageFlagBits::eUniformBuffer,
                                           "RTGI:TraceUBO");
        slot.denoise_ubo = CreateOwnedBuffer(sizeof(RtGiDenoiseUbo),
                                             vk::BufferUsageFlagBits::eUniformBuffer,
                                             "RTGI:DenoiseUBO");
        slot.stats_buf = CreateOwnedBuffer(sizeof(RtGiGpuCounters),
                                           vk::BufferUsageFlagBits::eStorageBuffer |
                                               vk::BufferUsageFlagBits::eTransferDst,
                                           "RTGI:StatsBuf");
        slot.rtao_trace_ubo = CreateOwnedBuffer(sizeof(RtRtaoTraceUbo),
                                                vk::BufferUsageFlagBits::eUniformBuffer,
                                                "RTAO:TraceUBO");
        slot.rtao_denoise_ubo = CreateOwnedBuffer(sizeof(RtGiDenoiseUbo),
                                                  vk::BufferUsageFlagBits::eUniformBuffer,
                                                  "RTAO:DenoiseUBO");
        slot.rtao_stats_buf = CreateOwnedBuffer(sizeof(RtRtaoGpuCounters),
                                                vk::BufferUsageFlagBits::eStorageBuffer |
                                                    vk::BufferUsageFlagBits::eTransferDst,
                                                "RTAO:StatsBuf");
        if (!slot.trace_ubo.mapped || !slot.denoise_ubo.mapped || !slot.stats_buf.mapped ||
            !slot.rtao_trace_ubo.mapped || !slot.rtao_denoise_ubo.mapped ||
            !slot.rtao_stats_buf.mapped) {
            init_failed_ = true;
            return false;
        }
        std::memset(slot.stats_buf.mapped, 0, sizeof(RtGiGpuCounters));
        std::memset(slot.rtao_stats_buf.mapped, 0, sizeof(RtRtaoGpuCounters));
        auto sets = Check<"alloc RT GI+RTAO frame sets">(dev.allocateDescriptorSets({
            .descriptorPool = *desc_pool_,
            .descriptorSetCount = u32(per_frame_dsls.size()),
            .pSetLayouts = per_frame_dsls.data(),
        }));
        slot.rad_set0 = sets[0];
        slot.trace_set0 = sets[1];
        slot.temporal_set0 = sets[2];
        slot.atrous_set0[0] = sets[3];
        slot.atrous_set0[1] = sets[4];
        slot.atrous_set0[2] = sets[5];
        slot.comp_set0 = sets[6];
        slot.debug_set0 = sets[7];
        slot.rtao_trace_set0 = sets[8];
        slot.rtao_temporal_set0 = sets[9];
        slot.rtao_atrous_set0[0] = sets[10];
        slot.rtao_atrous_set0[1] = sets[11];
        slot.rtao_atrous_set0[2] = sets[12];

        if (has_ts) {
            slot.timing_pool = Check<"create RT GI timing pool">(dev.createQueryPoolUnique({
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = kGiQueriesPerFrame,
            }));
            slot.rtao_timing_pool = Check<"create RTAO timing pool">(dev.createQueryPoolUnique({
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = kRtaoQueriesPerFrame,
            }));
        }
    }

    initialized_ = true;
    return true;
}

bool VkRtGiPass::EnsurePipelines() {
    if (pipes_ready_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    empty_set1_dsl_ =
        Check<"create RT GI empty Set 1 DSL">(dev.createDescriptorSetLayoutUnique({}));

    // 1. Rad SPD + Half-Res G-Buffer Pack DSL (10 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 10> rad_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    rad_set0_dsl_ = Check<"create RT GI rad DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(rad_b.size()),
        .pBindings = rad_b.data(),
    }));

    // 2. Pure RT-GI Trace DSL (16 bindings: adds binding 14 `tex_gi_hit_cache` + 15 `dst_gi_src`)
    const std::array<vk::DescriptorSetLayoutBinding, 16> trace_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {12u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {13u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {14u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {15u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    trace_set0_dsl_ = Check<"create RT GI trace DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(trace_b.size()),
        .pBindings = trace_b.data(),
    }));

    // 3. GI Temporal Accumulation + Moments DSL (12 bindings, +ObjectMotion)
    const std::array<vk::DescriptorSetLayoutBinding, 12> temp_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {10u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {11u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    temporal_set0_dsl_ = Check<"create RT GI temporal DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(temp_b.size()),
        .pBindings = temp_b.data(),
    }));

    // 4. GI A-Trous Variance-Guided Denoiser DSL (6 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 6> at_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    atrous_set0_dsl_ = Check<"create RT GI atrous DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(at_b.size()),
        .pBindings = at_b.data(),
    }));

    // 5. Full-Res Pure Additive GI Composite Fragment DSL (8 bindings — 0 AO reads!)
    const std::array<vk::DescriptorSetLayoutBinding, 8> comp_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {6u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {7u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
    }};
    comp_set0_dsl_ = Check<"create RT GI comp DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(comp_b.size()),
        .pBindings = comp_b.data(),
    }));

    // 6. Standardized X-Ray Debug Blit Fragment DSL (7 bindings: +binding 6 packed half-res G-Buffer)
    const std::array<vk::DescriptorSetLayoutBinding, 7> dbg_b{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {2u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {3u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
    }};
    debug_set0_dsl_ = Check<"create RT GI debug DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(dbg_b.size()),
        .pBindings = dbg_b.data(),
    }));

    // 7. RTAO Trace DSL (9 bindings, Set 0 -> Set 1 -> Set 2; 2x2 Bayer full-res)
    const std::array<vk::DescriptorSetLayoutBinding, 9> rtao_tr_b{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    rtao_trace_set0_dsl_ = Check<"create RTAO trace DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(rtao_tr_b.size()),
        .pBindings = rtao_tr_b.data(),
    }));

    // 8. RTAO Full-Res Temporal + G-Buffer Pack DSL (10 bindings, +ObjectMotion)
    const std::array<vk::DescriptorSetLayoutBinding, 10> rtao_tp_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {8u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {9u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    rtao_temporal_set0_dsl_ = Check<"create RTAO temporal DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(rtao_tp_b.size()),
        .pBindings = rtao_tp_b.data(),
    }));

    // 9. RTAO Full-Res A-Trous + Direct Native R8Unorm Out DSL (7 bindings)
    const std::array<vk::DescriptorSetLayoutBinding, 7> rtao_at_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    rtao_atrous_set0_dsl_ = Check<"create RTAO atrous DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(rtao_at_b.size()),
        .pBindings = rtao_at_b.data(),
    }));

    // Pipeline layouts (strict Set 0 -> Set 1 -> Set 2 contract on BOTH RT-GI Trace & RTAO Trace!)
    const vk::DescriptorSetLayout set2_dsl =
        (bindless_ && bindless_->IsAvailable() && bindless_->SetLayout())
            ? bindless_->SetLayout()
            : *fallback_set2_dsl_;

    const vk::PushConstantRange pre_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                        sizeof(RtGiPrePush)};
    const vk::DescriptorSetLayout rad_dsl = *rad_set0_dsl_;
    rad_pipe_layout_ = Check<"create RT GI rad PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &rad_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pre_pcr,
    }));

    const std::array<vk::DescriptorSetLayout, 3> trace_dsls{
        *trace_set0_dsl_,
        *empty_set1_dsl_,
        set2_dsl,
    };
    trace_pipe_layout_ = Check<"create RT GI trace PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(trace_dsls.size()),
        .pSetLayouts = trace_dsls.data(),
    }));

    const vk::DescriptorSetLayout temp_dsl = *temporal_set0_dsl_;
    temporal_pipe_layout_ = Check<"create RT GI temporal PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &temp_dsl,
    }));

    const vk::PushConstantRange at_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                       sizeof(RtGiAtrousPush)};
    const vk::DescriptorSetLayout at_dsl = *atrous_set0_dsl_;
    atrous_pipe_layout_ = Check<"create RT GI atrous PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &at_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &at_pcr,
    }));

    const vk::PushConstantRange comp_pcr{vk::ShaderStageFlagBits::eFragment, 0u,
                                         sizeof(RtGiCompPush)};
    const vk::DescriptorSetLayout comp_dsl = *comp_set0_dsl_;
    comp_pipe_layout_ = Check<"create RT GI comp PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &comp_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &comp_pcr,
    }));

    const vk::PushConstantRange dbg_pcr{vk::ShaderStageFlagBits::eFragment, 0u,
                                        sizeof(RtGiDebugPush)};
    const vk::DescriptorSetLayout dbg_dsl = *debug_set0_dsl_;
    debug_pipe_layout_ = Check<"create RT GI debug PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &dbg_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &dbg_pcr,
    }));

    const std::array<vk::DescriptorSetLayout, 3> rtao_trace_dsls{
        *rtao_trace_set0_dsl_,
        *empty_set1_dsl_,
        set2_dsl,
    };
    rtao_trace_pipe_layout_ = Check<"create RTAO trace PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(rtao_trace_dsls.size()),
        .pSetLayouts = rtao_trace_dsls.data(),
    }));

    const vk::DescriptorSetLayout rtao_tp_dsl = *rtao_temporal_set0_dsl_;
    rtao_temporal_pipe_layout_ = Check<"create RTAO temporal PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &rtao_tp_dsl,
    }));

    const vk::PushConstantRange rtao_at_pcr{vk::ShaderStageFlagBits::eCompute, 0u,
                                            sizeof(RtRtaoAtrousPush)};
    const vk::DescriptorSetLayout rtao_at_dsl = *rtao_atrous_set0_dsl_;
    rtao_atrous_pipe_layout_ = Check<"create RTAO atrous PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &rtao_at_dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &rtao_at_pcr,
    }));

    const vk::PipelineCache vk_pc =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : VK_NULL_HANDLE;
    const bool dump_stats = GetRtGiDiagEnv().pipeline_stats &&
                            instance_.IsPipelineExecutablePropertiesSupported();
    const vk::PipelineCreateFlags pflags =
        dump_stats ? vk::PipelineCreateFlagBits::eCaptureStatisticsKHR : vk::PipelineCreateFlags{};

    auto log_pipe_stats = [&](vk::Pipeline pipe, const char* name) {
        if (!dump_stats || !pipe) {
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
            std::string line = "[RTGI:PipeStats] ";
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
            std::fflush(stdout);
        }
    };

    auto make_cs_spec = [&](const u32* words, size_t bytes, vk::PipelineLayout pl, const char* name,
                            const vk::SpecializationInfo* spec) -> vk::UniquePipeline {
        auto mod = CreateShaderMod(dev, words, bytes);
        auto res = dev.createComputePipelineUnique(
            vk_pc, {
                       .flags = pflags,
                       .stage =
                           {
                               .stage = vk::ShaderStageFlagBits::eCompute,
                               .module = *mod,
                               .pName = "main",
                               .pSpecializationInfo = spec,
                           },
                       .layout = pl,
                   });
        if (res.result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "[RTGI] Failed to create compute pipeline {}", name);
            return {};
        }
        SetObjectName(dev, *res.value, name);
        log_pipe_stats(*res.value, name);
        return std::move(res.value);
    };
    auto make_cs = [&](const u32* words, size_t bytes, vk::PipelineLayout pl,
                       const char* name) -> vk::UniquePipeline {
        return make_cs_spec(words, bytes, pl, name, nullptr);
    };

    const u32 omm_spec_val = instance_.IsOpacityMicromapSupported() ? 1u : 0u;
    const vk::SpecializationMapEntry omm_spec_entry{
        .constantID = 7u, .offset = 0u, .size = sizeof(u32)};
    const vk::SpecializationInfo omm_spec_only{
        .mapEntryCount = 1u,
        .pMapEntries = &omm_spec_entry,
        .dataSize = sizeof(u32),
        .pData = &omm_spec_val,
    };

    rad_pipe_ = make_cs(RT_GI_RAD_SPD_COMP, sizeof(RT_GI_RAD_SPD_COMP), *rad_pipe_layout_,
                        "RTGI:RadSPD");
    trace_pipe_ = make_cs_spec(RT_GI_TRACE_COMP, sizeof(RT_GI_TRACE_COMP), *trace_pipe_layout_,
                               "RTGI:Trace", &omm_spec_only);
    temporal_pipe_ = make_cs(RT_GI_TEMPORAL_COMP, sizeof(RT_GI_TEMPORAL_COMP),
                             *temporal_pipe_layout_, "RTGI:Temporal");
    atrous_pipe_ = make_cs(RT_GI_ATROUS_COMP, sizeof(RT_GI_ATROUS_COMP), *atrous_pipe_layout_,
                           "RTGI:ATrous");
    struct RtaoSpecData {
        VkBool32 save_gi_hit;
        u32 omm_active;
    };
    const std::array<vk::SpecializationMapEntry, 2> rtao_spec_entries{{
        {.constantID = 0u, .offset = offsetof(RtaoSpecData, save_gi_hit), .size = sizeof(VkBool32)},
        {.constantID = 7u, .offset = offsetof(RtaoSpecData, omm_active), .size = sizeof(u32)},
    }};
    const RtaoSpecData spec_data_standalone{VK_FALSE, omm_spec_val};
    const RtaoSpecData spec_data_fused{VK_TRUE, omm_spec_val};
    const vk::SpecializationInfo spec_standalone{
        .mapEntryCount = static_cast<u32>(rtao_spec_entries.size()),
        .pMapEntries = rtao_spec_entries.data(),
        .dataSize = sizeof(RtaoSpecData),
        .pData = &spec_data_standalone,
    };
    const vk::SpecializationInfo spec_fused{
        .mapEntryCount = static_cast<u32>(rtao_spec_entries.size()),
        .pMapEntries = rtao_spec_entries.data(),
        .dataSize = sizeof(RtaoSpecData),
        .pData = &spec_data_fused,
    };
    rtao_trace_pipe_ = make_cs_spec(RT_RTAO_TRACE_COMP, sizeof(RT_RTAO_TRACE_COMP),
                                    *rtao_trace_pipe_layout_, "RTAO:TraceStandalone", &spec_standalone);
    rtao_trace_fused_pipe_ = make_cs_spec(RT_RTAO_TRACE_COMP, sizeof(RT_RTAO_TRACE_COMP),
                                          *rtao_trace_pipe_layout_, "RTAO:TraceFused", &spec_fused);
    rtao_temporal_pipe_ = make_cs(RT_RTAO_TEMPORAL_COMP, sizeof(RT_RTAO_TEMPORAL_COMP),
                                  *rtao_temporal_pipe_layout_, "RTAO:Temporal");
    rtao_atrous_pipe_ = make_cs(RT_RTAO_ATROUS_COMP, sizeof(RT_RTAO_ATROUS_COMP),
                                *rtao_atrous_pipe_layout_, "RTAO:ATrous");
    if (!rad_pipe_ || !trace_pipe_ || !temporal_pipe_ || !atrous_pipe_ || !rtao_trace_pipe_ ||
        !rtao_trace_fused_pipe_ || !rtao_temporal_pipe_ || !rtao_atrous_pipe_) {
        return false;
    }

    comp_vs_ = CreateShaderMod(dev, FULLSCREEN_VERT, sizeof(FULLSCREEN_VERT));
    comp_fs_ = CreateShaderMod(dev, RT_GI_COMPOSITE_FRAG, sizeof(RT_GI_COMPOSITE_FRAG));
    debug_fs_ = CreateShaderMod(dev, RT_GI_DEBUG_BLIT_FRAG, sizeof(RT_GI_DEBUG_BLIT_FRAG));

    pipes_ready_ = true;
    return true;
}

vk::Pipeline VkRtGiPass::GetOrCreateCompositePipeline(vk::Format color_format) {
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
    // Pure additive diffuse bounce (`dst_new.rgb = dst_old.rgb + gi_bounce`, preserving `dst_a`!).
    // Strictly ZERO post-lighting AO darkening -> guarantees 0 double AO with native RTAO/XeGTAO/VBAO!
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
    auto pipe = Check<"create RT GI composite pipeline">(dev.createGraphicsPipelineUnique(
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
    SetObjectName(dev, handle, "RTGI:Composite");
    comp_pipes_.emplace(color_format, std::move(pipe));
    return handle;
}

vk::Pipeline VkRtGiPass::GetOrCreateDebugPipeline(vk::Format color_format) {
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
    auto pipe = Check<"create RT GI debug pipeline">(dev.createGraphicsPipelineUnique(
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
    SetObjectName(dev, handle, "RTGI:DebugBlit");
    debug_pipes_.emplace(color_format, std::move(pipe));
    return handle;
}

bool VkRtGiPass::EnsureResolutionSync(u32 width, u32 height) {
    if (width < 16u || height < 16u) {
        return false;
    }
    if (alloc_w_ == width && alloc_h_ == height) {
        return true;
    }
    const u64 retire = scheduler_.CurrentTick();
    // Resolution changed: retire ALL active sub-pools cleanly so they reallocate in sync.
    ReleaseRtaoOnlyTargets(retire);
    ReleaseGiOnlyTargets(retire);
    ReleaseFusedHitCacheTarget(retire);

    alloc_w_ = width;
    alloc_h_ = height;
    half_w_ = std::max((width + 1u) >> 1u, 1u);
    half_h_ = std::max((height + 1u) >> 1u, 1u);
    has_prev_cam_ = false;
    return true;
}

bool VkRtGiPass::EnsureRtaoTargets(u32 width, u32 height) {
    if (!EnsureResolutionSync(width, height)) {
        return false;
    }
    if (rtao_raw_.view && rtao_ping_.view && rtao_hist_[0].view && rtao_hist_[1].view &&
        rtao_gbuf_[0].view && rtao_gbuf_[1].view) {
        return true;
    }
    // Native Full-Res Checkerboard Hardware RTAO targets (49.22 MiB @ 1440p, zero 720p upsampling!).
    rtao_raw_ = CreateOwnedImage(alloc_w_, alloc_h_, 1u, vk::Format::eR8Unorm, "RTAO:FullRawFinal",
                                 vk::ImageUsageFlagBits::eTransferSrc);
    rtao_ping_ = CreateOwnedImage(alloc_w_, alloc_h_, 1u, vk::Format::eR8Unorm, "RTAO:FullPing");
    for (u32 i = 0u; i < 2u; ++i) {
        rtao_gbuf_[i] = CreateOwnedImage(alloc_w_, alloc_h_, 1u, vk::Format::eR32Uint,
                                         i == 0u ? "RTAO:FullGbuf0" : "RTAO:FullGbuf1");
        rtao_hist_[i] = CreateOwnedImage(alloc_w_, alloc_h_, 1u, vk::Format::eR16Uint,
                                         i == 0u ? "RTAO:FullHist0" : "RTAO:FullHist1");
    }
    rtao_targets_primed_ = false;
    rtao_hist_slot_ = 0u;
    return bool(rtao_raw_.view && rtao_ping_.view && rtao_hist_[0].view && rtao_hist_[1].view &&
                rtao_gbuf_[0].view && rtao_gbuf_[1].view);
}

bool VkRtGiPass::EnsureGiTargets(u32 width, u32 height) {
    if (!EnsureResolutionSync(width, height)) {
        return false;
    }
    if (gi_gbuf_raw_.view && gi_gbuf_[0].view && gi_gbuf_[1].view && rad_pyramid_.view &&
        gi_raw_.view && gi_ping_.view && gi_src_mask_.view && gi_hist_[0].view &&
        gi_hist_[1].view && gi_moments_[0].view && gi_moments_[1].view) {
        return true;
    }
    gi_gbuf_raw_ = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eR32Uint, "RTGI:HalfGbufRaw");
    for (u32 i = 0u; i < 2u; ++i) {
        gi_gbuf_[i] = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eR32Uint,
                                       i == 0u ? "RTGI:GbufLen0" : "RTGI:GbufLen1");
    }
    rad_pyramid_ = CreateOwnedImage(half_w_, half_h_, kPyramidMips,
                                    vk::Format::eB10G11R11UfloatPack32, "RTGI:RadPyramid");
    gi_raw_ = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eB10G11R11UfloatPack32,
                               "RTGI:RawAndPing");
    gi_ping_ = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eB10G11R11UfloatPack32,
                                "RTGI:FinalDenoised", vk::ImageUsageFlagBits::eTransferSrc);
    gi_src_mask_ = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eR8Uint, "RTGI:HitSourceMask");
    for (u32 i = 0u; i < 2u; ++i) {
        // Strictly 16-bit FP16 history (zero 8-bit/11-bit banding!).
        gi_hist_[i] = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eR16G16B16A16Sfloat,
                                       i == 0u ? "RTGI:Hist0" : "RTGI:Hist1");
        gi_moments_[i] = CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eR16G16Sfloat,
                                          i == 0u ? "RTGI:Moments0" : "RTGI:Moments1");
    }
    gbuf_targets_primed_ = false;
    gi_targets_primed_ = false;
    gbuf_slot_ = 0u;
    gi_hist_slot_ = 0u;
    return bool(gi_gbuf_raw_.view && gi_gbuf_[0].view && gi_gbuf_[1].view && rad_pyramid_.view &&
                gi_raw_.view && gi_ping_.view && gi_src_mask_.view && gi_hist_[0].view &&
                gi_hist_[1].view && gi_moments_[0].view && gi_moments_[1].view);
}

bool VkRtGiPass::EnsureFusedHitCacheTarget(u32 width, u32 height) {
    if (!EnsureResolutionSync(width, height)) {
        return false;
    }
    if (gi_hit_cache_.view) {
        return true;
    }
    gi_hit_cache_ =
        CreateOwnedImage(half_w_, half_h_, 1u, vk::Format::eR32G32Uint, "RTAO:FusedGiHitCache");
    return bool(gi_hit_cache_.view);
}

void VkRtGiPass::ReleaseRtaoOnlyTargets(u64 retire_tick) {
    RetireImageDeferred(retire_tick, rtao_raw_);
    RetireImageDeferred(retire_tick, rtao_ping_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire_tick, rtao_gbuf_[i]);
        RetireImageDeferred(retire_tick, rtao_hist_[i]);
    }
    rtao_targets_primed_ = false;
}

void VkRtGiPass::ReleaseGiOnlyTargets(u64 retire_tick) {
    RetireImageDeferred(retire_tick, gi_gbuf_raw_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire_tick, gi_gbuf_[i]);
    }
    RetireImageDeferred(retire_tick, rad_pyramid_);
    RetireImageDeferred(retire_tick, gi_raw_);
    RetireImageDeferred(retire_tick, gi_ping_);
    RetireImageDeferred(retire_tick, gi_src_mask_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire_tick, gi_hist_[i]);
        RetireImageDeferred(retire_tick, gi_moments_[i]);
    }
    gbuf_targets_primed_ = false;
    gi_targets_primed_ = false;
}

void VkRtGiPass::ReleaseFusedHitCacheTarget(u64 retire_tick) {
    RetireImageDeferred(retire_tick, gi_hit_cache_);
}

void VkRtGiPass::PollCompletedTimings() {
    const float period_ns = instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod;
    if (period_ns <= 0.0f) {
        return;
    }
    const vk::Device dev = instance_.GetDevice();
    for (auto& slot : ring_) {
        if (slot.rtao_timing_pending && slot.rtao_timing_pool &&
            scheduler_.IsFree(slot.rtao_last_used_tick)) {
            std::array<u64, kRtaoQueriesPerFrame> ts{};
            const vk::Result res = dev.getQueryPoolResults(
                *slot.rtao_timing_pool, 0u, kRtaoQueriesPerFrame, sizeof(ts), ts.data(),
                sizeof(u64), vk::QueryResultFlagBits::e64);
            slot.rtao_timing_pending = false;
            if (res == vk::Result::eSuccess) {
                auto dt_ms = [&](u32 a, u32 b) noexcept -> float {
                    return (ts[b] > ts[a]) ? float(double(ts[b] - ts[a]) * double(period_ns) * 1e-6)
                                           : 0.0f;
                };
                const float tr = dt_ms(0u, 1u);
                const float dn = dt_ms(2u, 3u);
                const float up = dt_ms(4u, 5u);
                stats_.rtao_trace_ms =
                    (stats_.rtao_trace_ms > 0.0f) ? (stats_.rtao_trace_ms * 0.85f + tr * 0.15f) : tr;
                stats_.rtao_denoise_ms = (stats_.rtao_denoise_ms > 0.0f)
                                             ? (stats_.rtao_denoise_ms * 0.85f + dn * 0.15f)
                                             : dn;
                stats_.rtao_upsample_ms = (stats_.rtao_upsample_ms > 0.0f)
                                              ? (stats_.rtao_upsample_ms * 0.85f + up * 0.15f)
                                              : up;
                stats_.rtao_total_ms =
                    stats_.rtao_trace_ms + stats_.rtao_denoise_ms + stats_.rtao_upsample_ms;
            }
            if (slot.rtao_stats_buf.mapped) {
                if (!slot.rtao_stats_buf.is_coherent) {
                    vmaInvalidateAllocation(instance_.GetAllocator(), slot.rtao_stats_buf.alloc, 0u,
                                            sizeof(RtRtaoGpuCounters));
                }
                RtRtaoGpuCounters rcnt{};
                std::memcpy(&rcnt, slot.rtao_stats_buf.mapped, sizeof(rcnt));
                stats_.rtao_rays = rcnt.rtao_rays;
                const u32 traced_px = std::max(half_w_ * half_h_, 1u);
                stats_.ao_occluded_pct =
                    100.0f * static_cast<float>(rcnt.rtao_occluded) / static_cast<float>(traced_px);
            }
        }

        if (slot.timing_pending && slot.timing_pool && scheduler_.IsFree(slot.last_used_tick)) {
            std::array<u64, kGiQueriesPerFrame> ts{};
            const vk::Result res = dev.getQueryPoolResults(
                *slot.timing_pool, 0u, kGiQueriesPerFrame, sizeof(ts), ts.data(), sizeof(u64),
                vk::QueryResultFlagBits::e64);
            slot.timing_pending = false;
            if (res == vk::Result::eSuccess) {
                auto dt_ms = [&](u32 a, u32 b) noexcept -> float {
                    return (ts[b] > ts[a]) ? float(double(ts[b] - ts[a]) * double(period_ns) * 1e-6)
                                           : 0.0f;
                };
                const float pre = dt_ms(0u, 1u);
                const float tr = dt_ms(2u, 3u);
                const float tp = dt_ms(4u, 5u);
                const float at = dt_ms(6u, 7u);
                const float cp = dt_ms(8u, 9u);
                stats_.pre_ms = (stats_.pre_ms > 0.0f) ? (stats_.pre_ms * 0.85f + pre * 0.15f) : pre;
                stats_.trace_ms =
                    (stats_.trace_ms > 0.0f) ? (stats_.trace_ms * 0.85f + tr * 0.15f) : tr;
                stats_.temporal_ms =
                    (stats_.temporal_ms > 0.0f) ? (stats_.temporal_ms * 0.85f + tp * 0.15f) : tp;
                stats_.atrous_ms =
                    (stats_.atrous_ms > 0.0f) ? (stats_.atrous_ms * 0.85f + at * 0.15f) : at;
                stats_.composite_ms =
                    (stats_.composite_ms > 0.0f) ? (stats_.composite_ms * 0.85f + cp * 0.15f) : cp;
                stats_.total_ms = stats_.pre_ms + stats_.trace_ms + stats_.temporal_ms +
                                  stats_.atrous_ms + stats_.composite_ms;
            }
            if (slot.stats_buf.mapped) {
                if (!slot.stats_buf.is_coherent) {
                    vmaInvalidateAllocation(instance_.GetAllocator(), slot.stats_buf.alloc, 0u,
                                            sizeof(RtGiGpuCounters));
                }
                RtGiGpuCounters cnt{};
                std::memcpy(&cnt, slot.stats_buf.mapped, sizeof(cnt));
                stats_.traced_rays = cnt.traced_rays;
                stats_.screen_hits = cnt.screen_hits;
                stats_.offscreen_hits = cnt.offscreen_hits;
                stats_.sky_misses = cnt.sky_misses;
            }
        }
    }
}

void VkRtGiPass::ProcessFrameMaintenance() {
    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();
    const bool rtao_on = hw_supported_ && BbSettings::EffectiveRtaoEnabled();
    const bool gi_on = hw_supported_ && (BbSettings::EffectiveRtGiMode() > 0);

    if (!rtao_on && !gi_on) {
        if (initialized_ || alloc_w_ > 0u || total_vram_bytes_ > 0u) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        }
        stats_.active = false;
        stats_.rtao_active = false;
        stats_.rtao_fused = false;
        stats_.mode = 0u;
        stats_.debug_mode = 0u;
        stats_.rtao_debug_mode = 0u;
        stats_.rtao_trace_ms = 0.0f;
        stats_.rtao_denoise_ms = 0.0f;
        stats_.rtao_upsample_ms = 0.0f;
        stats_.rtao_total_ms = 0.0f;
        stats_.rtao_rays = 0u;
        stats_.pre_ms = 0.0f;
        stats_.trace_ms = 0.0f;
        stats_.temporal_ms = 0.0f;
        stats_.atrous_ms = 0.0f;
        stats_.composite_ms = 0.0f;
        stats_.total_ms = 0.0f;
        stats_.cpu_ms = 0.0f;
        stats_.traced_rays = 0u;
        stats_.screen_hits = 0u;
        stats_.offscreen_hits = 0u;
        stats_.sky_misses = 0u;
        stats_.ao_occluded_pct = 0.0f;
        PublishStats();
        return;
    }

    const u64 retire = scheduler_.CurrentTick();
    if (!rtao_on) {
        if (rtao_raw_.view) {
            ReleaseRtaoOnlyTargets(retire);
        }
        if (gi_hit_cache_.view) {
            ReleaseFusedHitCacheTarget(retire);
        }
        stats_.rtao_active = false;
        stats_.rtao_fused = false;
        stats_.rtao_debug_mode = 0u;
        stats_.rtao_trace_ms = 0.0f;
        stats_.rtao_denoise_ms = 0.0f;
        stats_.rtao_upsample_ms = 0.0f;
        stats_.rtao_total_ms = 0.0f;
        stats_.rtao_rays = 0u;
        stats_.ao_occluded_pct = 0.0f;
    }
    if (!gi_on) {
        if (rad_pyramid_.view) {
            ReleaseGiOnlyTargets(retire);
        }
        if (gi_hit_cache_.view) {
            ReleaseFusedHitCacheTarget(retire);
        }
        stats_.active = false;
        stats_.rtao_fused = false;
        stats_.mode = 0u;
        stats_.debug_mode = 0u;
        stats_.pre_ms = 0.0f;
        stats_.trace_ms = 0.0f;
        stats_.temporal_ms = 0.0f;
        stats_.atrous_ms = 0.0f;
        stats_.composite_ms = 0.0f;
        stats_.total_ms = 0.0f;
        stats_.cpu_ms = 0.0f;
        stats_.traced_rays = 0u;
        stats_.screen_hits = 0u;
        stats_.offscreen_hits = 0u;
        stats_.sky_misses = 0u;
    }
    PublishStats();
}

void VkRtGiPass::ReleaseDisabledTargets(bool wait_idle) {
    if (wait_idle) {
        scheduler_.Finish();
    }
    const u64 retire = scheduler_.CurrentTick();
    RetireImageDeferred(retire, gi_gbuf_raw_);
    for (u32 i = 0u; i < 2u; ++i) {
        RetireImageDeferred(retire, gi_gbuf_[i]);
    }
    ReleaseRtaoOnlyTargets(retire);
    ReleaseGiOnlyTargets(retire);
    ReleaseFusedHitCacheTarget(retire);

    for (auto& slot : ring_) {
        RetireBufferDeferred(retire, slot.trace_ubo);
        RetireBufferDeferred(retire, slot.denoise_ubo);
        RetireBufferDeferred(retire, slot.stats_buf);
        RetireBufferDeferred(retire, slot.rtao_trace_ubo);
        RetireBufferDeferred(retire, slot.rtao_denoise_ubo);
        RetireBufferDeferred(retire, slot.rtao_stats_buf);
        slot.rad_set0 = VK_NULL_HANDLE;
        slot.trace_set0 = VK_NULL_HANDLE;
        slot.temporal_set0 = VK_NULL_HANDLE;
        slot.atrous_set0.fill(VK_NULL_HANDLE);
        slot.comp_set0 = VK_NULL_HANDLE;
        slot.debug_set0 = VK_NULL_HANDLE;
        slot.rtao_trace_set0 = VK_NULL_HANDLE;
        slot.rtao_temporal_set0 = VK_NULL_HANDLE;
        slot.rtao_atrous_set0.fill(VK_NULL_HANDLE);
        slot.timing_pending = false;
        slot.last_used_tick = 0u;
        slot.rtao_timing_pending = false;
        slot.rtao_last_used_tick = 0u;
        if (!wait_idle) {
            const vk::Device dev = instance_.GetDevice();
            if (slot.timing_pool) {
                const vk::QueryPool qp = slot.timing_pool.release();
                scheduler_.DeferOperation([dev, qp] { dev.destroyQueryPool(qp); });
            }
            if (slot.rtao_timing_pool) {
                const vk::QueryPool rqp = slot.rtao_timing_pool.release();
                scheduler_.DeferOperation([dev, rqp] { dev.destroyQueryPool(rqp); });
            }
        }
    }
    RetireBufferDeferred(retire, dummy_ssbo_);
    RetireBufferDeferred(retire, dummy_meta_buf_);
    RetireImageDeferred(retire, dummy_rg32ui_ro_);
    RetireImageDeferred(retire, dummy_rg32ui_rw_);
    RetireImageDeferred(retire, dummy_r8ui_ro_);
    RetireImageDeferred(retire, dummy_r16f_ro_);

    if (wait_idle) {
        DrainDeferredDeletions(/*force_all=*/true);
        for (auto& slot : ring_) {
            slot.timing_pool.reset();
            slot.rtao_timing_pool.reset();
        }
        comp_pipes_.clear();
        debug_pipes_.clear();
        comp_vs_.reset();
        comp_fs_.reset();
        debug_fs_.reset();
        rad_pipe_.reset();
        trace_pipe_.reset();
        temporal_pipe_.reset();
        atrous_pipe_.reset();
        rtao_trace_pipe_.reset();
        rtao_trace_fused_pipe_.reset();
        rtao_temporal_pipe_.reset();
        rtao_atrous_pipe_.reset();
        rad_pipe_layout_.reset();
        trace_pipe_layout_.reset();
        temporal_pipe_layout_.reset();
        atrous_pipe_layout_.reset();
        comp_pipe_layout_.reset();
        debug_pipe_layout_.reset();
        rtao_trace_pipe_layout_.reset();
        rtao_temporal_pipe_layout_.reset();
        rtao_atrous_pipe_layout_.reset();
        desc_pool_.reset();
        fallback_set2_pool_.reset();
        empty_set1_ = VK_NULL_HANDLE;
        fallback_set2_ = VK_NULL_HANDLE;
        empty_set1_dsl_.reset();
        rad_set0_dsl_.reset();
        trace_set0_dsl_.reset();
        temporal_set0_dsl_.reset();
        atrous_set0_dsl_.reset();
        comp_set0_dsl_.reset();
        debug_set0_dsl_.reset();
        rtao_trace_set0_dsl_.reset();
        rtao_temporal_set0_dsl_.reset();
        rtao_atrous_set0_dsl_.reset();
        fallback_set2_dsl_.reset();
        fallback_tex_view_.reset();
        if (fallback_tex_img_.image) {
            fallback_tex_img_.Destroy();
            fallback_tex_img_ = VideoCore::HostImage{};
        }
        samp_point_.reset();
        samp_linear_.reset();
        pipes_ready_ = false;
        initialized_ = false;
        total_vram_bytes_ = 0u;
    } else {
        const vk::Device dev = instance_.GetDevice();
        if (desc_pool_) {
            const vk::DescriptorPool dp = desc_pool_.release();
            scheduler_.DeferOperation([dev, dp] { dev.destroyDescriptorPool(dp); });
        }
        if (fallback_set2_pool_) {
            const vk::DescriptorPool fdp = fallback_set2_pool_.release();
            scheduler_.DeferOperation([dev, fdp] { dev.destroyDescriptorPool(fdp); });
        }
        empty_set1_ = VK_NULL_HANDLE;
        fallback_set2_ = VK_NULL_HANDLE;
        initialized_ = false;
        DrainDeferredDeletions(/*force_all=*/false);
    }

    alloc_w_ = 0u;
    alloc_h_ = 0u;
    half_w_ = 0u;
    half_h_ = 0u;
    gbuf_targets_primed_ = false;
    rtao_targets_primed_ = false;
    gi_targets_primed_ = false;
    has_prev_cam_ = false;
    cur_frame_cam_captured_ = false;
    ran_this_frame_ = false;
    rtao_ran_this_frame_ = false;
    rtao_fused_this_frame_ = false;
    PublishStats();
}

bool VkRtGiPass::ComputeHistoryValid(const CameraMotion::SsrCameraSnapshot& cam, u32 width,
                                     u32 height, float out_reproject[12],
                                     float& out_cam_speed) noexcept {
    out_reproject[0] = 1.0f; out_reproject[1] = 0.0f; out_reproject[2] = 0.0f; out_reproject[3] = 0.0f;
    out_reproject[4] = 0.0f; out_reproject[5] = 1.0f; out_reproject[6] = 0.0f; out_reproject[7] = 0.0f;
    out_reproject[8] = 0.0f; out_reproject[9] = 0.0f; out_reproject[10] = 1.0f; out_reproject[11] = 0.0f;
    out_cam_speed = 0.0f;
    if (!has_prev_cam_ || !cam.valid || !prev_cam_.valid || width != alloc_w_ ||
        height != alloc_h_) {
        return false;
    }
    const float dx = cam.inv_view[3] - prev_cam_.inv_view[3];
    const float dy = cam.inv_view[7] - prev_cam_.inv_view[7];
    const float dz = cam.inv_view[11] - prev_cam_.inv_view[11];
    const float pos_delta = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float rot_cos = cam.view[8] * prev_cam_.view[8] + cam.view[9] * prev_cam_.view[9] +
                          cam.view[10] * prev_cam_.view[10];
    if (pos_delta > 8.0f || rot_cos < 0.70f) {
        return false;
    }
    const float ang_spd = std::sqrt(std::max(0.0f, 1.0f - rot_cos)) * 8.0f;
    out_cam_speed = std::clamp(pos_delta * 1.2f + ang_spd, 0.0f, 1.0f);
    MulViewMat3x4(prev_cam_.view.data(), cam.inv_view.data(), out_reproject);
    return true;
}

bool VkRtGiPass::ExecuteRtaoStage(const RtRtaoFrameInputs& in) {
    if (!hw_supported_ || !in.depth_view || !in.normal_view || !in.dst_ao_view ||
        in.width < 32u || in.height < 32u || !in.cam.valid) {
        return false;
    }
    if (!rt_accel_.BuildFrame(in.cam)) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    if (!tlas || !meta_buf || rt_accel_.ActiveInstanceCount() == 0u) {
        return false;
    }

    const u32 w = in.width;
    const u32 h = in.height;
    const bool want_fused_gi = (in.also_rt_gi_mode > 0);
    if (!EnsureInitialized() || !EnsureRtaoTargets(w, h)) {
        return false;
    }
    if (want_fused_gi && !EnsureFusedHitCacheTarget(w, h)) {
        return false;
    }

    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();
    BeginFrameStep(w, h);

    rtao_hist_slot_ ^= 1u;
    const u32 cur_r = rtao_hist_slot_;
    const u32 prev_r = rtao_hist_slot_ ^ 1u;

    const RtGiDiagEnv& diag = GetRtGiDiagEnv();
    const bool has_bindless =
        bindless_ && bindless_->IsAvailable() && bindless_->DescriptorSet() != VK_NULL_HANDLE;
    const vk::DescriptorSet set2_ds = has_bindless ? bindless_->DescriptorSet() : fallback_set2_;
    if (!set2_ds) {
        return false;
    }

    const u32 ridx = rtao_ring_idx_ % kFramesInFlight;
    ++rtao_ring_idx_;
    auto& slot = ring_[ridx];
    if (!slot.rtao_trace_ubo.mapped || !slot.rtao_denoise_ubo.mapped || !slot.rtao_trace_set0) {
        return false;
    }
    if (slot.rtao_last_used_tick != 0u && !scheduler_.IsFree(slot.rtao_last_used_tick)) {
        scheduler_.Wait(slot.rtao_last_used_tick);
    }

    // 1. Populate RTAO Trace UBO
    RtRtaoTraceUbo tubo{};
    std::memcpy(tubo.cur_inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(tubo.cur_inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(tubo.cur_inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(tubo.cur_proj, in.cam.proj.data(), 16u);
    tubo.cur_jitter_inv_half[0] = in.cam.jitter[0] / float(w);
    tubo.cur_jitter_inv_half[1] = in.cam.jitter[1] / float(h);
    tubo.cur_jitter_inv_half[2] = 1.0f / float(half_w_);
    tubo.cur_jitter_inv_half[3] = 1.0f / float(half_h_);
    tubo.inv_full_ranges[0] = 1.0f / float(w);
    tubo.inv_full_ranges[1] = 1.0f / float(h);
    tubo.inv_full_ranges[2] = kRtGiDefaultAoRadiusM;
    tubo.inv_full_ranges[3] =
        (in.also_rt_gi_mode >= 3)
            ? kRtGiDefaultMaxDistHighM
            : ((in.also_rt_gi_mode == 2) ? kRtGiDefaultMaxDistMedM : kRtGiDefaultMaxDistLowM);
    tubo.dims[0] = half_w_;
    tubo.dims[1] = half_h_;
    tubo.dims[2] = w;
    tubo.dims[3] = h;
    u32 tflags = 0u;
    if (want_fused_gi) {
        tflags |= kRtRtaoTraceFlagSaveGiHit;
        if (in.also_rt_gi_mode >= 3) {
            tflags |= kRtRtaoTraceFlagGiFullHalfRes;
        } else if (in.also_rt_gi_mode == 1) {
            tflags |= kRtRtaoTraceFlagGiQuarterHalfRes;
        }
    }
    if (has_bindless) {
        tflags |= kRtRtaoTraceFlagHasBindless;
    }
    if (!diag.trace_enabled) {
        tflags |= kRtRtaoTraceFlagSkipRayQuery;
    }
    tubo.params[0] = tflags;
    tubo.params[1] = frame_idx_;
    tubo.params[2] = frame_idx_ & 1u;
    tubo.params[3] = 0u;
    // Tight near-camera bias (default 2.5 mm, runtime env override `BB_RT_RTAO_BIAS_MM=1..40`):
    // keeps ray origin strictly inside tight 1.5 cm hood/collar cavities while `clamp_above_geo_plane`
    // + distance scaling keeps distant flat flagstones & columns 100% self-intersection-free!
    static const float kRtaoNearBiasM = []() {
        const char* s = std::getenv("BB_RT_RTAO_BIAS_MM");
        if (s && s[0] != '\0') {
            char* end = nullptr;
            const float mm = std::strtof(s, &end);
            if (end != s && std::isfinite(mm)) {
                const float clamped = std::clamp(mm, 1.0f, 40.0f);
                std::printf("[RTAO:DiagEnv] BB_RT_RTAO_BIAS_MM=%.1f mm\n", clamped);
                std::fflush(stdout);
                return clamped * 0.001f;
            }
        }
        return 0.0025f;
    }();
    static const bool kRtaoSkipReproj = []() {
        const char* s = std::getenv("BB_RT_RTAO_REPROJ");
        const bool skip = (s && (std::strcmp(s, "0") == 0 || std::strcmp(s, "off") == 0));
        if (skip) {
            std::printf("[RTAO:DiagEnv] BB_RT_RTAO_REPROJ=0 (reprojection disabled, prev_uv=uv)\n");
            std::fflush(stdout);
        }
        return skip;
    }();
    tubo.tunings[0] = kRtaoNearBiasM;
    tubo.tunings[1] = 0.0018f;
    tubo.tunings[2] = 1.35f;
    tubo.tunings[3] = 0.0f;
    std::memcpy(slot.rtao_trace_ubo.mapped, &tubo, sizeof(tubo));
    if (!slot.rtao_trace_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.rtao_trace_ubo.alloc, 0u, sizeof(tubo));
    }

    // 2. Populate Full-Res RTAO Denoise UBO
    RtGiDenoiseUbo dubo{};
    float reproj[12]{};
    float cam_speed = 0.0f;
    const bool hist_valid = rtao_targets_primed_ && diag.temporal_enabled &&
                            ComputeHistoryValid(in.cam, w, h, reproj, cam_speed);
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
    dubo.dims[2] = w;
    dubo.dims[3] = h;
    u32 dflags = 0u;
    if (hist_valid) {
        dflags |= kRtGiDenoiseFlagHistValid;
    }
    if (!diag.atrous_enabled) {
        dflags |= kRtGiDenoiseFlagSkipAtrous;
    }
    if (kRtaoSkipReproj) {
        dflags |= (1u << 3u);
    }
    if (in.obj_motion_view) {
        dflags |= kRtGiDenoiseFlagHasObjMotion;
    }
    const float max_hist = 12.0f;
    dubo.ctrl[0] = dflags;
    dubo.ctrl[1] = frame_idx_;
    std::memcpy(&dubo.ctrl[2], &cam_speed, sizeof(float));
    std::memcpy(&dubo.ctrl[3], &max_hist, sizeof(float));
    dubo.atrous[0] = 2.0f;
    dubo.atrous[1] = 10.0f;
    dubo.atrous[2] = 0.025f;
    dubo.atrous[3] = 0.55f;
    dubo.inv_dims[0] = 1.0f / float(w);
    dubo.inv_dims[1] = 1.0f / float(h);
    dubo.inv_dims[2] = 1.0f / float(w);
    dubo.inv_dims[3] = 1.0f / float(h);
    std::memcpy(slot.rtao_denoise_ubo.mapped, &dubo, sizeof(dubo));
    if (!slot.rtao_denoise_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.rtao_denoise_ubo.alloc, 0u, sizeof(dubo));
    }

    cur_frame_cam_ = in.cam;
    cur_frame_cam_captured_ = true;

    // 3. Descriptor updates (Full-Res Checkerboard Trace -> Temporal -> 2-Pass A-Trous + Native Out)
    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo dst_ao_g{VK_NULL_HANDLE, in.dst_ao_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo raw_g{VK_NULL_HANDLE, *rtao_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo raw_r{VK_NULL_HANDLE, *rtao_raw_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo ping_g{VK_NULL_HANDLE, *rtao_ping_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo ping_r{VK_NULL_HANDLE, *rtao_ping_.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rh_cg{VK_NULL_HANDLE, *rtao_hist_[cur_r].view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo rh_cr{VK_NULL_HANDLE, *rtao_hist_[cur_r].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rh_pr{VK_NULL_HANDLE, *rtao_hist_[prev_r].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rg_cg{VK_NULL_HANDLE, *rtao_gbuf_[cur_r].view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo rg_cr{VK_NULL_HANDLE, *rtao_gbuf_[cur_r].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo rg_pr{VK_NULL_HANDLE, *rtao_gbuf_[prev_r].view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo hit_g{
        VK_NULL_HANDLE, want_fused_gi ? *gi_hit_cache_.view : *dummy_rg32ui_rw_.view,
        vk::ImageLayout::eGeneral};

    const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.rtao_trace_ubo.handle}, 0u, sizeof(tubo)};
    const vk::DescriptorBufferInfo dubo_bi{vk::Buffer{slot.rtao_denoise_ubo.handle}, 0u, sizeof(dubo)};
    const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.rtao_stats_buf.handle}, 0u,
                                         sizeof(RtRtaoGpuCounters)};

    std::array<vk::WriteDescriptorSet, 48> ws{};
    u32 wn = 0u;
    auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                  const vk::DescriptorImageInfo* ii) {
        ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
    };
    auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                  const vk::DescriptorBufferInfo* bi) {
        ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
    };

    // Pass 1: 2x2 Bayer Trace (`1280x720 = 921k` rays @ 1440p, 100% RT Core occupancy!)
    ws[wn++] = {
        .pNext = &as_w,
        .dstSet = slot.rtao_trace_set0,
        .dstBinding = 0u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
    };
    pb(slot.rtao_trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    pb(slot.rtao_trace_set0, 2u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
    pi(slot.rtao_trace_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.rtao_trace_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.rtao_trace_set0, 5u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.rtao_trace_set0, 6u, vk::DescriptorType::eStorageImage, &raw_g);
    pi(slot.rtao_trace_set0, 7u, vk::DescriptorType::eStorageImage, &hit_g);
    pb(slot.rtao_trace_set0, 8u, vk::DescriptorType::eStorageBuffer, &st_bi);

    // Pass 2: Full-Res 2x2 Bayer Temporal + Full-Res G-Buffer Pack (`rtao_gbuf_[cur_r]`)
    const vk::DescriptorImageInfo rtao_obj_mv_ii =
        in.obj_motion_view
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.obj_motion_view, in.obj_motion_layout}
            : rg_pr;
    pb(slot.rtao_temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.rtao_temporal_set0, 1u, vk::DescriptorType::eSampledImage, &raw_r);
    pi(slot.rtao_temporal_set0, 2u, vk::DescriptorType::eSampledImage, &rh_pr);
    pi(slot.rtao_temporal_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.rtao_temporal_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.rtao_temporal_set0, 5u, vk::DescriptorType::eSampledImage, &rg_pr);
    pi(slot.rtao_temporal_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.rtao_temporal_set0, 7u, vk::DescriptorType::eStorageImage, &rh_cg);
    pi(slot.rtao_temporal_set0, 8u, vk::DescriptorType::eStorageImage, &rg_cg);
    pi(slot.rtao_temporal_set0, 9u, vk::DescriptorType::eSampledImage, &rtao_obj_mv_ii);

    // Pass 3a: Full-Res A-Trous 0 (step=1, 3x3, `rtao_hist_[cur_r]` -> `rtao_raw_`)
    pb(slot.rtao_atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.rtao_atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &rh_cr);
    pi(slot.rtao_atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &ping_r); // unused on pass 0
    pi(slot.rtao_atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &rg_cr);
    pi(slot.rtao_atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.rtao_atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &raw_g);
    pi(slot.rtao_atrous_set0[0], 6u, vk::DescriptorType::eStorageImage, &dst_ao_g);

    // Pass 3b: Full-Res A-Trous 1 (step=2, 5-tap cross, `rtao_raw_` -> `rtao_ping_`)
    pb(slot.rtao_atrous_set0[1], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.rtao_atrous_set0[1], 1u, vk::DescriptorType::eSampledImage, &rh_cr);
    pi(slot.rtao_atrous_set0[1], 2u, vk::DescriptorType::eSampledImage, &raw_r);
    pi(slot.rtao_atrous_set0[1], 3u, vk::DescriptorType::eSampledImage, &rg_cr);
    pi(slot.rtao_atrous_set0[1], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.rtao_atrous_set0[1], 5u, vk::DescriptorType::eStorageImage, &ping_g);
    pi(slot.rtao_atrous_set0[1], 6u, vk::DescriptorType::eStorageImage, &dst_ao_g);

    // Pass 3c: Full-Res A-Trous 2 (step=3, 5-tap diagonal, `rtao_ping_` -> `rtao_raw_` + native `dst_ao_view`)
    pb(slot.rtao_atrous_set0[2], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.rtao_atrous_set0[2], 1u, vk::DescriptorType::eSampledImage, &rh_cr);
    pi(slot.rtao_atrous_set0[2], 2u, vk::DescriptorType::eSampledImage, &ping_r);
    pi(slot.rtao_atrous_set0[2], 3u, vk::DescriptorType::eSampledImage, &rg_cr);
    pi(slot.rtao_atrous_set0[2], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.rtao_atrous_set0[2], 5u, vk::DescriptorType::eStorageImage, &raw_g);
    pi(slot.rtao_atrous_set0[2], 6u, vk::DescriptorType::eStorageImage, &dst_ao_g);

    dev.updateDescriptorSets(wn, ws.data(), 0u, nullptr);

    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Ssao_GenReproj);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x3C00A001ULL, w, h, want_fused_gi ? 1u : 0u),
                   [w, h, want_fused_gi] {
                       return fmt::format("Hardware RTAO Full-Res{} {}x{} [VK_KHR_ray_query]",
                                          want_fused_gi ? " (Fused+GI)" : "", w, h);
                   });
    }

    const vk::QueryPool qpool = slot.rtao_timing_pool ? *slot.rtao_timing_pool : VK_NULL_HANDLE;
    const bool need_prime_rtao = !rtao_targets_primed_;
    rtao_targets_primed_ = true;

    const u32 trace_gx = (half_w_ + 7u) >> 3u;
    const u32 trace_gy = (half_h_ + 7u) >> 3u;
    const u32 full_gx = (w + 7u) >> 3u;
    const u32 full_gy = (h + 7u) >> 3u;

    const RtRtaoAtrousPush at_pc0{1, 0u, 0u, 1.0f};
    const RtRtaoAtrousPush at_pc1{2, 1u, 0u, 1.0f};
    const RtRtaoAtrousPush at_pc2{3, 2u, 1u | ((in.rtao_debug_mode == 2) ? 2u : 0u), 1.0f};

    const vk::Buffer st_h{slot.rtao_stats_buf.handle};
    const vk::Image raw_img = rtao_raw_.img.image;
    const vk::Image ping_img = rtao_ping_.img.image;
    const vk::Image rh_cur_img = rtao_hist_[cur_r].img.image;
    const vk::Image rh_prv_img = rtao_hist_[prev_r].img.image;
    const vk::Image rg_cur_img = rtao_gbuf_[cur_r].img.image;
    const vk::Image rg_prv_img = rtao_gbuf_[prev_r].img.image;
    const vk::Image hit_img = want_fused_gi ? gi_hit_cache_.img.image : VK_NULL_HANDLE;

    const vk::ImageLayout raw_old = rtao_raw_.layout;
    const vk::ImageLayout rh_cur_old = rtao_hist_[cur_r].layout;
    const vk::ImageLayout rg_cur_old = rtao_gbuf_[cur_r].layout;
    const vk::ImageLayout hit_old = want_fused_gi ? gi_hit_cache_.layout : vk::ImageLayout::eUndefined;

    rtao_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    rtao_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    rtao_hist_[cur_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    rtao_gbuf_[cur_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (need_prime_rtao) {
        rtao_hist_[prev_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        rtao_gbuf_[prev_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    if (want_fused_gi) {
        gi_hit_cache_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    const vk::Pipeline tr_p = want_fused_gi ? *rtao_trace_fused_pipe_ : *rtao_trace_pipe_;
    const vk::PipelineLayout tr_pl = *rtao_trace_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> tr_sets{slot.rtao_trace_set0, empty_set1_, set2_ds};
    const vk::Pipeline tp_p = *rtao_temporal_pipe_;
    const vk::PipelineLayout tp_pl = *rtao_temporal_pipe_layout_;
    const vk::DescriptorSet tp_ds = slot.rtao_temporal_set0;
    const vk::Pipeline at_p = *rtao_atrous_pipe_;
    const vk::PipelineLayout at_pl = *rtao_atrous_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> at_ds = slot.rtao_atrous_set0;

    scheduler_.Record([qpool, st_h, need_prime_rtao, want_fused_gi, raw_img, ping_img, rh_cur_img,
                       rh_prv_img, rg_cur_img, rg_prv_img, hit_img, raw_old, rh_cur_old,
                       rg_cur_old, hit_old, tr_p, tr_pl, tr_sets, tp_p, tp_pl, tp_ds, at_p, at_pl,
                       at_ds, at_pc0, at_pc1, at_pc2, trace_gx, trace_gy, full_gx,
                       full_gy](vk::CommandBuffer cmdbuf) {
        const auto cs = vk::PipelineStageFlagBits2::eComputeShader;
        const auto fs = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto wr = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto rd = vk::AccessFlagBits2::eShaderSampledRead;
        const vk::ImageSubresourceRange one{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};

        if (qpool) {
            cmdbuf.resetQueryPool(qpool, 0u, kRtaoQueriesPerFrame);
        }
        cmdbuf.fillBuffer(st_h, 0u, sizeof(RtRtaoGpuCounters), 0u);

        std::array<vk::ImageMemoryBarrier2, 5> b0{};
        u32 n0 = 0u;
        b0[n0++] = MakeImgBarrier(raw_img, one, raw_old, vk::ImageLayout::eGeneral, cs, wr);
        if (want_fused_gi) {
            b0[n0++] = MakeImgBarrier(hit_img, one, hit_old, vk::ImageLayout::eGeneral, cs, wr);
        }
        if (need_prime_rtao) {
            b0[n0++] = MakeImgBarrier(rh_prv_img, one, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
            b0[n0++] = MakeImgBarrier(rg_prv_img, one, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
            b0[n0++] = MakeImgBarrier(ping_img, one, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
        }
        const vk::BufferMemoryBarrier2 sb{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = cs,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | wr,
            .buffer = st_h,
            .size = sizeof(RtRtaoGpuCounters),
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &sb,
            .imageMemoryBarrierCount = n0,
            .pImageMemoryBarriers = b0.data(),
        });

        // Pass 1: 2x2 Bayer Full-Res Trace (`1280x720 = 921k` rays @ 1440p)
        if (qpool) {
            cmdbuf.writeTimestamp2(cs, qpool, 0u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, tr_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tr_pl, 0u, u32(tr_sets.size()),
                                  tr_sets.data(), 0u, nullptr);
        cmdbuf.dispatch(trace_gx, trace_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(cs, qpool, 1u);
        }

        std::array<vk::ImageMemoryBarrier2, 4> b1{};
        u32 n1 = 0u;
        b1[n1++] = MakeImgBarrier(raw_img, one, vk::ImageLayout::eGeneral,
                                  vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
        b1[n1++] = MakeImgBarrier(rh_cur_img, one, rh_cur_old, vk::ImageLayout::eGeneral, cs, wr);
        b1[n1++] = MakeImgBarrier(rg_cur_img, one, rg_cur_old, vk::ImageLayout::eGeneral, cs, wr);
        if (want_fused_gi) {
            b1[n1++] = MakeImgBarrier(hit_img, one, vk::ImageLayout::eGeneral,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = n1, .pImageMemoryBarriers = b1.data()});

        // Pass 2: Full-Res 2x2 Bayer Temporal Accumulation + Full-Res G-Buffer Pack
        if (qpool) {
            cmdbuf.writeTimestamp2(cs, qpool, 2u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, tp_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tp_pl, 0u, 1u, &tp_ds, 0u,
                                  nullptr);
        cmdbuf.dispatch(full_gx, full_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(cs, qpool, 3u);
        }

        const std::array<vk::ImageMemoryBarrier2, 3> b2{{
            MakeImgBarrier(rh_cur_img, one, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
            MakeImgBarrier(rg_cur_img, one, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
            MakeImgBarrier(raw_img, one, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs, wr),
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(b2.size()),
                                 .pImageMemoryBarriers = b2.data()});

        // Pass 3: Full-Res 3-Pass Geometry-Guided A-Trous (step=1,2,4) + Direct Native R8Unorm Out
        if (qpool) {
            cmdbuf.writeTimestamp2(cs, qpool, 4u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[0], 0u,
                                  nullptr);
        cmdbuf.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(at_pc0), &at_pc0);
        cmdbuf.dispatch(full_gx, full_gy, 1u);

        const std::array<vk::ImageMemoryBarrier2, 2> b3{{
            MakeImgBarrier(raw_img, one, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
            MakeImgBarrier(ping_img, one, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs, wr),
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(b3.size()),
                                 .pImageMemoryBarriers = b3.data()});

        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[1], 0u,
                                  nullptr);
        cmdbuf.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(at_pc1), &at_pc1);
        cmdbuf.dispatch(full_gx, full_gy, 1u);

        const std::array<vk::ImageMemoryBarrier2, 2> b3b{{
            MakeImgBarrier(ping_img, one, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
            MakeImgBarrier(raw_img, one, vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::ImageLayout::eGeneral, cs, wr),
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(b3b.size()),
                                 .pImageMemoryBarriers = b3b.data()});

        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[2], 0u,
                                  nullptr);
        cmdbuf.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(at_pc2), &at_pc2);
        cmdbuf.dispatch(full_gx, full_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(cs, qpool, 5u);
        }

        const vk::ImageMemoryBarrier2 b4 = MakeImgBarrier(
            raw_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
            cs | fs, rd);
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b4});
    });

    slot.rtao_last_used_tick = scheduler_.CurrentTick();
    rt_accel_.NoteConsumerSubmitTick(slot.rtao_last_used_tick);
    slot.rtao_timing_pending = (qpool != VK_NULL_HANDLE);
    rtao_ran_this_frame_ = true;
    rtao_fused_this_frame_ = want_fused_gi;
    rtao_fused_mode_ = want_fused_gi ? in.also_rt_gi_mode : 0;
    last_rtao_depth_view_ = in.depth_view;
    last_rtao_depth_layout_ = in.depth_layout;

    stats_.rtao_active = true;
    stats_.rtao_fused = want_fused_gi;
    stats_.rtao_debug_mode = static_cast<u8>(in.rtao_debug_mode);
    stats_.width = w;
    stats_.height = h;
    PublishStats();
    return true;
}

bool VkRtGiPass::Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                         const RtGiFrameInputs& in, int mode, vk::Image proxy_img, u32 proxy_w,
                         u32 proxy_h) {
    if (!hw_supported_ || mode <= 0 || !hdr_view || !in.depth_view || !in.normal_view ||
        !in.g0_view || !in.g2_view || !in.cam.valid) {
        return false;
    }
    if (!rt_accel_.BuildFrame(in.cam)) {
        return false;
    }
    const vk::AccelerationStructureKHR tlas = rt_accel_.ActiveTlas();
    const vk::Buffer meta_buf = rt_accel_.ActiveMetaBuffer();
    if (!tlas || !meta_buf || rt_accel_.ActiveInstanceCount() == 0u) {
        return false;
    }

    const auto cpu_t0 = std::chrono::steady_clock::now();
    const u32 w = (proxy_img && proxy_w >= 32u && proxy_h >= 32u) ? proxy_w : hdr_image.info.size.width;
    const u32 h = (proxy_img && proxy_w >= 32u && proxy_h >= 32u) ? proxy_h : hdr_image.info.size.height;
    if (w < 16u || h < 16u) {
        return false;
    }

    const bool res_matches_rtao = (alloc_w_ == w && alloc_h_ == h);
    const bool use_fused_hit = rtao_fused_this_frame_ && res_matches_rtao &&
                               bool(gi_hit_cache_.view) && (rtao_fused_mode_ == mode);

    if (!EnsureInitialized() || !EnsureGiTargets(w, h)) {
        return false;
    }

    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();
    BeginFrameStep(w, h);

    gi_hist_slot_ ^= 1u;
    gbuf_slot_ ^= 1u;
    const u32 cur_h = gi_hist_slot_;
    const u32 prev_h = gi_hist_slot_ ^ 1u;
    const u32 cur_g = gbuf_slot_;
    const u32 prev_g = gbuf_slot_ ^ 1u;

    const RtGiMode gmode =
        (mode >= 3) ? RtGiMode::High : ((mode == 2) ? RtGiMode::Medium : RtGiMode::Low);
    const bool full_half = (gmode == RtGiMode::High);
    const bool quarter_half = (gmode == RtGiMode::Low);
    const RtGiDiagEnv& diag = GetRtGiDiagEnv();

    const bool has_bindless =
        bindless_ && bindless_->IsAvailable() && bindless_->DescriptorSet() != VK_NULL_HANDLE;
    const vk::DescriptorSet set2_ds = has_bindless ? bindless_->DescriptorSet() : fallback_set2_;
    if (!set2_ds) {
        return false;
    }

    vk::Buffer lights_buf{dummy_ssbo_.handle};
    u32 light_count = 0u;
    if (in.clustered_lights) {
        const vk::Buffer lb = in.clustered_lights->ActiveLightsBuffer();
        const u32 lc = in.clustered_lights->ActiveLightCount();
        if (lb && lc > 0u) {
            lights_buf = lb;
            light_count = lc;
        }
    }

    const u32 ridx = gi_ring_idx_ % kFramesInFlight;
    ++gi_ring_idx_;
    auto& slot = ring_[ridx];
    if (!slot.trace_ubo.mapped || !slot.denoise_ubo.mapped || !slot.rad_set0 || !slot.trace_set0) {
        return false;
    }
    if (slot.last_used_tick != 0u && !scheduler_.IsFree(slot.last_used_tick)) {
        scheduler_.Wait(slot.last_used_tick);
    }

    // 1. Populate Pure RT-GI Trace UBO
    RtGiTraceUbo tubo{};
    std::memcpy(tubo.cur_inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(tubo.cur_inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(tubo.cur_inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(tubo.cur_view_row0, &in.cam.view[0], 16u);
    std::memcpy(tubo.cur_view_row1, &in.cam.view[4], 16u);
    std::memcpy(tubo.cur_view_row2, &in.cam.view[8], 16u);
    std::memcpy(tubo.cur_proj, in.cam.proj.data(), 16u);
    tubo.cur_jitter_inv_half[0] = in.cam.jitter[0] / float(w);
    tubo.cur_jitter_inv_half[1] = in.cam.jitter[1] / float(h);
    tubo.cur_jitter_inv_half[2] = 1.0f / float(half_w_);
    tubo.cur_jitter_inv_half[3] = 1.0f / float(half_h_);
    tubo.dims[0] = half_w_;
    tubo.dims[1] = half_h_;
    tubo.dims[2] = w;
    tubo.dims[3] = h;

    u32 tflags = kRtGiTraceFlagMoonShadowRay;
    if (full_half) {
        tflags |= kRtGiTraceFlagFullHalfRes;
    } else if (quarter_half) {
        tflags |= kRtGiTraceFlagQuarterHalfRes | kRtGiTraceFlagCutoutOpaque;
    }
    if (use_fused_hit) {
        tflags |= kRtGiTraceFlagUseCachedGiHit;
    }
    if (has_bindless) {
        tflags |= kRtGiTraceFlagHasBindless;
    }
    if (in.dir_valid && in.dir_ssbo_info.buffer) {
        tflags |= kRtGiTraceFlagHasDirLight;
    }
    if (in.fog_valid && in.fog_ssbo_info.buffer) {
        tflags |= kRtGiTraceFlagHasFogCb;
    }
    if (light_count > 0u) {
        tflags |= kRtGiTraceFlagHasClusterLights;
    }
    if (!diag.trace_enabled) {
        tflags |= kRtGiTraceFlagSkipRayQuery;
    }

    tubo.params0[0] = tflags;
    tubo.params0[1] = frame_idx_;
    tubo.params0[2] = light_count;
    tubo.params0[3] = in.dir_d0_dword_offset;
    tubo.params1[0] = in.fog_d0_dword_offset;
    tubo.params1[1] = kPyramidMips - 1u;
    tubo.params1[2] = (gmode == RtGiMode::High)
                          ? 96u
                          : ((gmode == RtGiMode::Medium) ? 64u : 32u);
    tubo.params1[3] = frame_idx_ & 1u;
    const float baked_scale = BbSettings::EffectiveBakedLightmapScale();
    const float rt_replace_w = std::clamp(1.0f - baked_scale, 0.0f, 1.0f);
    tubo.tunings[0] = kRtGiDefaultAoRadiusM;
    tubo.tunings[1] =
        (gmode == RtGiMode::High)
            ? kRtGiDefaultMaxDistHighM
            : ((gmode == RtGiMode::Medium) ? kRtGiDefaultMaxDistMedM : kRtGiDefaultMaxDistLowM);
    // Hybrid mode (baked_scale = 1.0): zero sky-dome wash on top of Bloodborne's native IBL/DOL.
    // As baked_scale drops toward 0.0 (Pure RT lighting test), RT-GI smoothly takes over true
    // ray-traced Gothic midnight sky visibility (strictly decoupled from surface bounce_scale!).
    tubo.tunings[2] = 0.34f * rt_replace_w;
    // Bound single-ray diffuse bounce energy (`2.0..2.6` linear HDR) so ultra-bright specular
    // glints / candle pixels never create white firefly sparkles on moving skinned characters.
    tubo.tunings[3] = 2.0f + 0.6f * rt_replace_w;
    tubo.prev_inv_dims[0] = 1.0f / float(w);
    tubo.prev_inv_dims[1] = 1.0f / float(h);
    tubo.prev_inv_dims[2] = 1.45f + 0.95f * rt_replace_w;
    tubo.prev_inv_dims[3] = baked_scale;
    std::memcpy(slot.trace_ubo.mapped, &tubo, sizeof(tubo));
    if (!slot.trace_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.trace_ubo.alloc, 0u, sizeof(tubo));
    }

    // 2. Populate GI Denoise UBO
    RtGiDenoiseUbo dubo{};
    float reproj[12]{};
    float cam_speed = 0.0f;
    const bool hist_valid = gi_targets_primed_ && gbuf_targets_primed_ && diag.temporal_enabled &&
                            ComputeHistoryValid(in.cam, w, h, reproj, cam_speed);
    std::memcpy(dubo.reproject_row0, &reproj[0], 16u);
    std::memcpy(dubo.reproject_row1, &reproj[4], 16u);
    std::memcpy(dubo.reproject_row2, &reproj[8], 16u);
    std::memcpy(dubo.cur_proj, in.cam.proj.data(), 16u);
    std::memcpy(dubo.prev_proj, hist_valid ? prev_cam_.proj.data() : in.cam.proj.data(), 16u);
    dubo.jitter_params[0] = in.cam.jitter[0] / float(w);
    dubo.jitter_params[1] = in.cam.jitter[1] / float(h);
    dubo.jitter_params[2] = hist_valid ? (prev_cam_.jitter[0] / float(w)) : dubo.jitter_params[0];
    dubo.jitter_params[3] = hist_valid ? (prev_cam_.jitter[1] / float(h)) : dubo.jitter_params[1];
    dubo.dims[0] = half_w_;
    dubo.dims[1] = half_h_;
    dubo.dims[2] = w;
    dubo.dims[3] = h;
    u32 dflags = 0u;
    if (hist_valid) {
        dflags |= kRtGiDenoiseFlagHistValid;
    }
    if (full_half) {
        dflags |= kRtGiDenoiseFlagFullHalfRes;
    } else if (quarter_half) {
        dflags |= kRtGiDenoiseFlagQuarterHalfRes;
    }
    if (!diag.atrous_enabled) {
        dflags |= kRtGiDenoiseFlagSkipAtrous;
    }
    if (in.obj_motion_view) {
        dflags |= kRtGiDenoiseFlagHasObjMotion;
    }
    const float max_hist = (gmode == RtGiMode::High)
                               ? 24.0f
                               : ((gmode == RtGiMode::Medium) ? 28.0f : 32.0f);
    dubo.ctrl[0] = dflags;
    dubo.ctrl[1] = frame_idx_ & 3u;
    std::memcpy(&dubo.ctrl[2], &cam_speed, sizeof(float));
    std::memcpy(&dubo.ctrl[3], &max_hist, sizeof(float));
    dubo.atrous[0] = 2.4f;
    dubo.atrous[1] = 8.0f;
    dubo.atrous[2] = 0.08f;
    dubo.atrous[3] = 0.35f;
    dubo.inv_dims[0] = 1.0f / float(half_w_);
    dubo.inv_dims[1] = 1.0f / float(half_h_);
    dubo.inv_dims[2] = 1.0f / float(w);
    dubo.inv_dims[3] = 1.0f / float(h);
    std::memcpy(slot.denoise_ubo.mapped, &dubo, sizeof(dubo));
    if (!slot.denoise_ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.denoise_ubo.alloc, 0u, sizeof(dubo));
    }

    cur_frame_cam_ = in.cam;
    cur_frame_cam_captured_ = true;

    // 3. Batch descriptor updates
    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo hdr_ro{VK_NULL_HANDLE, hdr_view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo g0_ii{VK_NULL_HANDLE, in.g0_view, in.g0_layout};
    const vk::DescriptorImageInfo g2_ii{VK_NULL_HANDLE, in.g2_view, in.g2_layout};

    const vk::DescriptorImageInfo rad_all{VK_NULL_HANDLE, *rad_pyramid_.view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo raw_g{VK_NULL_HANDLE, *gi_raw_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo raw_r{VK_NULL_HANDLE, *gi_raw_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo ping_g{VK_NULL_HANDLE, *gi_ping_.view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo ping_r{VK_NULL_HANDLE, *gi_ping_.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo src_g{VK_NULL_HANDLE, *gi_src_mask_.view,
                                        vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo hit_ro{
        VK_NULL_HANDLE, use_fused_hit ? *gi_hit_cache_.view : *dummy_rg32ui_ro_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbraw_g{VK_NULL_HANDLE, *gi_gbuf_raw_.view,
                                          vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gbraw_r{VK_NULL_HANDLE, *gi_gbuf_raw_.view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo h_cg{VK_NULL_HANDLE, *gi_hist_[cur_h].view,
                                       vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo h_cr{VK_NULL_HANDLE, *gi_hist_[cur_h].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo h_pr{VK_NULL_HANDLE, *gi_hist_[prev_h].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo m_cg{VK_NULL_HANDLE, *gi_moments_[cur_h].view,
                                       vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo m_cr{VK_NULL_HANDLE, *gi_moments_[cur_h].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo m_pr{VK_NULL_HANDLE, *gi_moments_[prev_h].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo g_cg{VK_NULL_HANDLE, *gi_gbuf_[cur_g].view,
                                       vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo g_cr{VK_NULL_HANDLE, *gi_gbuf_[cur_g].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo g_pr{VK_NULL_HANDLE, *gi_gbuf_[prev_g].view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};

    std::array<vk::DescriptorImageInfo, kPyramidMips> rad_m{};
    for (u32 m = 0u; m < kPyramidMips; ++m) {
        rad_m[m] = {VK_NULL_HANDLE, *rad_pyramid_.mip_views[m], vk::ImageLayout::eGeneral};
    }

    const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &tlas,
    };
    const vk::DescriptorBufferInfo meta_bi{meta_buf, 0u, VK_WHOLE_SIZE};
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
                                            sizeof(RtGiGpuCounters)};

    std::array<vk::WriteDescriptorSet, 72> writes{};
    u32 wn = 0u;
    auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                  const vk::DescriptorImageInfo* ii) {
        writes[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
    };
    auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t,
                  const vk::DescriptorBufferInfo* bi) {
        writes[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
    };

    // Rad SPD + Half G-Buffer
    pi(slot.rad_set0, 0u, vk::DescriptorType::eSampledImage, &hdr_ro);
    pi(slot.rad_set0, 1u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.rad_set0, 2u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.rad_set0, 3u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.rad_set0, 4u, vk::DescriptorType::eSampler, &sl_ii);
    for (u32 m = 0u; m < kPyramidMips; ++m) {
        pi(slot.rad_set0, 5u + m, vk::DescriptorType::eStorageImage, &rad_m[m]);
    }
    pi(slot.rad_set0, 9u, vk::DescriptorType::eStorageImage, &gbraw_g);

    // Trace (16 bindings)
    writes[wn++] = {
        .pNext = &as_w,
        .dstSet = slot.trace_set0,
        .dstBinding = 0u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eAccelerationStructureKHR,
    };
    pb(slot.trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
    pb(slot.trace_set0, 2u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
    pi(slot.trace_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.trace_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.trace_set0, 5u, vk::DescriptorType::eSampledImage, &g0_ii);
    pi(slot.trace_set0, 6u, vk::DescriptorType::eSampledImage, &rad_all);
    pi(slot.trace_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.trace_set0, 8u, vk::DescriptorType::eSampler, &sl_ii);
    pb(slot.trace_set0, 9u, vk::DescriptorType::eStorageBuffer, &lights_bi);
    pb(slot.trace_set0, 10u, vk::DescriptorType::eStorageBuffer, &dir_bi);
    pb(slot.trace_set0, 11u, vk::DescriptorType::eStorageBuffer, &fog_bi);
    pi(slot.trace_set0, 12u, vk::DescriptorType::eStorageImage, &raw_g);
    pb(slot.trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &stats_bi);
    pi(slot.trace_set0, 14u, vk::DescriptorType::eSampledImage, &hit_ro);
    pi(slot.trace_set0, 15u, vk::DescriptorType::eStorageImage, &src_g);

    // Temporal
    const vk::DescriptorImageInfo gi_obj_mv_ii =
        in.obj_motion_view
            ? vk::DescriptorImageInfo{VK_NULL_HANDLE, in.obj_motion_view, in.obj_motion_layout}
            : g_pr;
    pb(slot.temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.temporal_set0, 1u, vk::DescriptorType::eSampledImage, &raw_r);
    pi(slot.temporal_set0, 2u, vk::DescriptorType::eSampledImage, &h_pr);
    pi(slot.temporal_set0, 3u, vk::DescriptorType::eSampledImage, &m_pr);
    pi(slot.temporal_set0, 4u, vk::DescriptorType::eSampledImage, &gbraw_r);
    pi(slot.temporal_set0, 5u, vk::DescriptorType::eSampledImage, &g_pr);
    pi(slot.temporal_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.temporal_set0, 7u, vk::DescriptorType::eSampler, &sl_ii);
    pi(slot.temporal_set0, 8u, vk::DescriptorType::eStorageImage, &h_cg);
    pi(slot.temporal_set0, 9u, vk::DescriptorType::eStorageImage, &m_cg);
    pi(slot.temporal_set0, 10u, vk::DescriptorType::eStorageImage, &g_cg);
    pi(slot.temporal_set0, 11u, vk::DescriptorType::eSampledImage, &gi_obj_mv_ii);

    // A-Trous Pass 0..2
    pb(slot.atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &h_cr);
    pi(slot.atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &m_cr);
    pi(slot.atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &g_cr);
    pi(slot.atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &ping_g);

    pb(slot.atrous_set0[1], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.atrous_set0[1], 1u, vk::DescriptorType::eSampledImage, &ping_r);
    pi(slot.atrous_set0[1], 2u, vk::DescriptorType::eSampledImage, &m_cr);
    pi(slot.atrous_set0[1], 3u, vk::DescriptorType::eSampledImage, &g_cr);
    pi(slot.atrous_set0[1], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.atrous_set0[1], 5u, vk::DescriptorType::eStorageImage, &raw_g);

    pb(slot.atrous_set0[2], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
    pi(slot.atrous_set0[2], 1u, vk::DescriptorType::eSampledImage, &raw_r);
    pi(slot.atrous_set0[2], 2u, vk::DescriptorType::eSampledImage, &m_cr);
    pi(slot.atrous_set0[2], 3u, vk::DescriptorType::eSampledImage, &g_cr);
    pi(slot.atrous_set0[2], 4u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.atrous_set0[2], 5u, vk::DescriptorType::eStorageImage, &ping_g);

    // Full-Res Pure Additive Composite (8 bindings)
    pi(slot.comp_set0, 0u, vk::DescriptorType::eSampledImage, &ping_r);
    pi(slot.comp_set0, 1u, vk::DescriptorType::eSampledImage, &g_cr);
    pi(slot.comp_set0, 2u, vk::DescriptorType::eSampledImage, &dep_ii);
    pi(slot.comp_set0, 3u, vk::DescriptorType::eSampledImage, &nrm_ii);
    pi(slot.comp_set0, 4u, vk::DescriptorType::eSampledImage, &g0_ii);
    pi(slot.comp_set0, 5u, vk::DescriptorType::eSampledImage, &g2_ii);
    pi(slot.comp_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
    pi(slot.comp_set0, 7u, vk::DescriptorType::eSampler, &sl_ii);

    dev.updateDescriptorSets(wn, writes.data(), 0u, nullptr);

    // 4. Transition HDR image to ShaderReadOnly for RadSPD
    scheduler_.EndRendering();
    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 32u && proxy_h >= 32u);
    if (!use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                         vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderSampledRead);
        runtime_.FlushBarriers();
    }
    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_Ssgi);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x3C3D0001ULL, w, h,
                                         static_cast<u32>(mode) | (use_fused_hit ? 8u : 0u)),
                   [w, h, mode, use_fused_hit] {
                       return fmt::format("RT-GI ({}{}) {}x{} [VK_KHR_ray_query]",
                                          mode >= 3 ? "High" : (mode == 2 ? "Medium" : "Low"),
                                          use_fused_hit ? "/Fused" : "", w, h);
                   });
    }

    const vk::Pipeline comp_pipe = GetOrCreateCompositePipeline(hdr_image.info.pixel_format);
    const vk::QueryPool qpool = slot.timing_pool ? *slot.timing_pool : VK_NULL_HANDLE;
    const bool need_prime_gi = !gi_targets_primed_;
    const bool need_prime_gbuf = !gbuf_targets_primed_;
    gi_targets_primed_ = true;
    gbuf_targets_primed_ = true;

    const RtGiPrePush pre_pc{half_w_, half_h_, in.cam.proj[2], in.cam.proj[3], 4.5f, 0u, 0u, 0u};
    const int gi_dbg_mode = BbSettings::EffectiveRtGiDebugMode();
    const u32 comp_flags = (gi_dbg_mode == 2) ? kRtGiCompFlagSplitRight : 0u;
    const RtGiCompPush comp_pc{
        1.0f / float(half_w_),
        1.0f / float(half_h_),
        in.cam.proj[2],
        in.cam.proj[3],
        ClampRtGiIntensity(in.intensity),
        0.0f,
        comp_flags,
        72.0f,
    };

    const u32 half_gx = (half_w_ + 7u) >> 3u;
    const u32 half_gy = (half_h_ + 7u) >> 3u;
    const bool run_full_atrous = diag.atrous_enabled;

    const vk::Buffer stats_buf_h{slot.stats_buf.handle};
    const vk::Image rad_img = rad_pyramid_.img.image;
    const vk::Image raw_img = gi_raw_.img.image;
    const vk::Image ping_img = gi_ping_.img.image;
    const vk::Image src_img = gi_src_mask_.img.image;
    const vk::Image gbraw_img = gi_gbuf_raw_.img.image;
    const vk::Image hcur_img = gi_hist_[cur_h].img.image;
    const vk::Image hprv_img = gi_hist_[prev_h].img.image;
    const vk::Image mcur_img = gi_moments_[cur_h].img.image;
    const vk::Image mprv_img = gi_moments_[prev_h].img.image;
    const vk::Image gcur_img = gi_gbuf_[cur_g].img.image;
    const vk::Image gprv_img = gi_gbuf_[prev_g].img.image;

    const vk::ImageLayout rad_old = rad_pyramid_.layout;
    const vk::ImageLayout raw_old = gi_raw_.layout;
    const vk::ImageLayout ping_old = gi_ping_.layout;
    const vk::ImageLayout src_old = gi_src_mask_.layout;
    const vk::ImageLayout gbraw_old = gi_gbuf_raw_.layout;
    const vk::ImageLayout hcur_old = gi_hist_[cur_h].layout;
    const vk::ImageLayout mcur_old = gi_moments_[cur_h].layout;
    const vk::ImageLayout gcur_old = gi_gbuf_[cur_g].layout;

    rad_pyramid_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_src_mask_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_gbuf_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_moments_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    gi_gbuf_[cur_g].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (need_prime_gi) {
        gi_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_moments_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    if (need_prime_gbuf) {
        gi_gbuf_[prev_g].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    const vk::Pipeline rad_p = *rad_pipe_;
    const vk::PipelineLayout rad_pl = *rad_pipe_layout_;
    const vk::DescriptorSet rad_ds = slot.rad_set0;
    const vk::Pipeline trace_p = *trace_pipe_;
    const vk::PipelineLayout trace_pl = *trace_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> trace_sets{slot.trace_set0, empty_set1_, set2_ds};
    const vk::Pipeline temp_p = *temporal_pipe_;
    const vk::PipelineLayout temp_pl = *temporal_pipe_layout_;
    const vk::DescriptorSet temp_ds = slot.temporal_set0;
    const vk::Pipeline at_p = *atrous_pipe_;
    const vk::PipelineLayout at_pl = *atrous_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> at_ds = slot.atrous_set0;
    const vk::PipelineLayout comp_pl = *comp_pipe_layout_;
    const vk::DescriptorSet comp_ds = slot.comp_set0;

    scheduler_.Record([qpool, stats_buf_h, use_proxy, proxy_img, need_prime_gi, need_prime_gbuf,
                       run_full_atrous, rad_img, raw_img, ping_img, src_img, gbraw_img, hcur_img,
                       hprv_img, mcur_img, mprv_img, gcur_img, gprv_img, rad_old, raw_old, ping_old,
                       src_old, gbraw_old, hcur_old, mcur_old, gcur_old, rad_p, rad_pl, rad_ds,
                       trace_p, trace_pl, trace_sets, temp_p, temp_pl, temp_ds, at_p, at_pl, at_ds,
                       pre_pc, half_gx, half_gy](vk::CommandBuffer cmdbuf) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto fs_st = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto cs_wr = vk::AccessFlagBits2::eShaderStorageWrite;
        const auto cs_rd = vk::AccessFlagBits2::eShaderSampledRead;
        const vk::ImageSubresourceRange one_mip{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageSubresourceRange pyr_mips{vk::ImageAspectFlagBits::eColor, 0u, kPyramidMips,
                                                 0u, 1u};

        if (qpool) {
            cmdbuf.resetQueryPool(qpool, 0u, kGiQueriesPerFrame);
        }
        cmdbuf.fillBuffer(stats_buf_h, 0u, sizeof(RtGiGpuCounters), 0u);

        std::array<vk::ImageMemoryBarrier2, 9> b0{};
        u32 n0 = 0u;
        if (use_proxy) {
            b0[n0++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = cs_rd,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = proxy_img,
                .subresourceRange = one_mip,
            };
        }
        b0[n0++] = MakeImgBarrier(rad_img, pyr_mips, rad_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        b0[n0++] = MakeImgBarrier(gbraw_img, one_mip, gbraw_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        b0[n0++] = MakeImgBarrier(raw_img, one_mip, raw_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        b0[n0++] = MakeImgBarrier(src_img, one_mip, src_old, vk::ImageLayout::eGeneral, cs_st, cs_wr);
        if (need_prime_gi) {
            b0[n0++] = MakeImgBarrier(hprv_img, one_mip, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
            b0[n0++] = MakeImgBarrier(mprv_img, one_mip, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
        }
        if (need_prime_gbuf) {
            b0[n0++] = MakeImgBarrier(gprv_img, one_mip, vk::ImageLayout::eUndefined,
                                      vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd);
        }
        const vk::BufferMemoryBarrier2 stats_bar{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | cs_wr,
            .buffer = stats_buf_h,
            .offset = 0u,
            .size = sizeof(RtGiGpuCounters),
        };
        cmdbuf.pipelineBarrier2({
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &stats_bar,
            .imageMemoryBarrierCount = n0,
            .pImageMemoryBarriers = b0.data(),
        });

        // Pass 1: Pre — Half-Res HDR Radiance SPD + Packed Half-Res G-Buffer
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 0u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, rad_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, rad_pl, 0u, 1u, &rad_ds, 0u,
                                  nullptr);
        cmdbuf.pushConstants(rad_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pre_pc), &pre_pc);
        cmdbuf.dispatch(half_gx, half_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 1u);
        }

        const std::array<vk::ImageMemoryBarrier2, 2> b1{{
            MakeImgBarrier(rad_img, pyr_mips, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
            MakeImgBarrier(gbraw_img, one_mip, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(b1.size()),
                                 .pImageMemoryBarriers = b1.data()});

        // Pass 2: Pure RT-GI Trace / Fused Hit Shading
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 2u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, trace_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, trace_pl, 0u,
                                  u32(trace_sets.size()), trace_sets.data(), 0u, nullptr);
        cmdbuf.dispatch(half_gx, half_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 3u);
        }

        const std::array<vk::ImageMemoryBarrier2, 5> b2{{
            MakeImgBarrier(raw_img, one_mip, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(src_img, one_mip, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, fs_st, cs_rd),
            MakeImgBarrier(hcur_img, one_mip, hcur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(mcur_img, one_mip, mcur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
            MakeImgBarrier(gcur_img, one_mip, gcur_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(b2.size()),
                                 .pImageMemoryBarriers = b2.data()});

        // Pass 3: 16-bit FP16 Temporal Accumulation + Moments
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 4u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, temp_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, temp_pl, 0u, 1u, &temp_ds, 0u,
                                  nullptr);
        cmdbuf.dispatch(half_gx, half_gy, 1u);
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 5u);
        }

        const std::array<vk::ImageMemoryBarrier2, 4> b3{{
            MakeImgBarrier(hcur_img, one_mip, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(mcur_img, one_mip, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
            MakeImgBarrier(gcur_img, one_mip, vk::ImageLayout::eGeneral,
                           vk::ImageLayout::eShaderReadOnlyOptimal, cs_st | fs_st, cs_rd),
            MakeImgBarrier(ping_img, one_mip, ping_old, vk::ImageLayout::eGeneral, cs_st, cs_wr),
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(b3.size()),
                                 .pImageMemoryBarriers = b3.data()});

        // Pass 4: 3-Pass Variance-Guided A-Trous (`step = 1, 2, 4`)
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 6u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);
        {
            const RtGiAtrousPush p0{1, 0u, 0u, 0u};
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[0], 0u,
                                      nullptr);
            cmdbuf.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p0), &p0);
            cmdbuf.dispatch(half_gx, half_gy, 1u);
        }
        if (run_full_atrous) {
            const std::array<vk::ImageMemoryBarrier2, 2> ba1{{
                MakeImgBarrier(ping_img, one_mip, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(raw_img, one_mip, vk::ImageLayout::eShaderReadOnlyOptimal,
                               vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(ba1.size()),
                                     .pImageMemoryBarriers = ba1.data()});
            const RtGiAtrousPush p1{2, 1u, 0u, 0u};
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[1], 0u,
                                      nullptr);
            cmdbuf.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p1), &p1);
            cmdbuf.dispatch(half_gx, half_gy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 2> ba2{{
                MakeImgBarrier(raw_img, one_mip, vk::ImageLayout::eGeneral,
                               vk::ImageLayout::eShaderReadOnlyOptimal, cs_st, cs_rd),
                MakeImgBarrier(ping_img, one_mip, vk::ImageLayout::eShaderReadOnlyOptimal,
                               vk::ImageLayout::eGeneral, cs_st, cs_wr),
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(ba2.size()),
                                     .pImageMemoryBarriers = ba2.data()});
            const RtGiAtrousPush p2{4, 2u, 0u, 0u};
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[2], 0u,
                                      nullptr);
            cmdbuf.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p2), &p2);
            cmdbuf.dispatch(half_gx, half_gy, 1u);
        }
        if (qpool) {
            cmdbuf.writeTimestamp2(cs_st, qpool, 7u);
        }

        std::array<vk::ImageMemoryBarrier2, 2> b4{};
        u32 n4 = 0u;
        b4[n4++] = MakeImgBarrier(ping_img, one_mip, vk::ImageLayout::eGeneral,
                                  vk::ImageLayout::eShaderReadOnlyOptimal, fs_st, cs_rd);
        if (use_proxy) {
            b4[n4++] = {
                .srcStageMask = cs_st,
                .srcAccessMask = cs_rd,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = proxy_img,
                .subresourceRange = one_mip,
            };
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = n4, .pImageMemoryBarriers = b4.data()});
    });

    // Pass 5: Full-Res Pure Additive GI Composite
    if (!use_proxy) {
        runtime_.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                         vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime_.FlushBarriers();
    }

    scheduler_.Record([qpool, hdr_view, comp_pipe, comp_pl, comp_ds, comp_pc, w,
                       h](vk::CommandBuffer cmdbuf) {
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, qpool, 8u);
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
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {w, h}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, comp_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, comp_pl, 0u, 1u, &comp_ds, 0u,
                                  nullptr);
        cmdbuf.pushConstants(comp_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(comp_pc),
                             &comp_pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
        if (qpool) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eColorAttachmentOutput, qpool, 9u);
        }
    });

    slot.last_used_tick = scheduler_.CurrentTick();
    rt_accel_.NoteConsumerSubmitTick(slot.last_used_tick);
    slot.timing_pending = (qpool != VK_NULL_HANDLE);
    ran_this_frame_ = true;
    last_depth_view_ = in.depth_view;
    last_depth_layout_ = in.depth_layout;

    const float cpu_ms =
        float(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cpu_t0)
                  .count());
    stats_.active = true;
    stats_.rtao_fused = use_fused_hit;
    stats_.mode = static_cast<u8>(gmode);
    stats_.debug_mode = static_cast<u8>(gi_dbg_mode);
    stats_.width = w;
    stats_.height = h;
    stats_.cpu_ms = (stats_.cpu_ms > 0.0f) ? (stats_.cpu_ms * 0.85f + cpu_ms * 0.15f) : cpu_ms;
    PublishStats();
    return true;
}

bool VkRtGiPass::ExecuteDebugBlit(u32 debug_mode, float intensity, vk::Format hdr_format,
                                  vk::ImageView hdr_rt_view, vk::Image proxy_img,
                                  vk::ImageLayout proxy_restore_layout, u32 width, u32 height,
                                  vk::ImageView fallback_depth_view,
                                  vk::ImageLayout fallback_depth_layout) {
    const vk::ImageView dv = last_depth_view_ ? last_depth_view_ : fallback_depth_view;
    const vk::ImageLayout dl = last_depth_view_ ? last_depth_layout_ : fallback_depth_layout;
    if (!ran_this_frame_ || !initialized_ || !gi_ping_.view || !gi_src_mask_.view || !dv ||
        !hdr_rt_view || (debug_mode != 3u && debug_mode != 4u) || width < 16u || height < 16u) {
        return false;
    }
    const u32 ridx = (gi_ring_idx_ + kFramesInFlight - 1u) % kFramesInFlight;
    auto& slot = ring_[ridx];
    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo gi_ii{VK_NULL_HANDLE, *gi_ping_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, dv, dl};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo src_ii{VK_NULL_HANDLE, *gi_src_mask_.view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo ao_ii{
        VK_NULL_HANDLE, rtao_raw_.view ? *rtao_raw_.view : *dummy_r16f_ro_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbuf_ii{
        VK_NULL_HANDLE, gi_gbuf_[gbuf_slot_].view ? *gi_gbuf_[gbuf_slot_].view : *dummy_r8ui_ro_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const std::array<vk::WriteDescriptorSet, 7> ws{{
        {.dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gi_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &src_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ao_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gbuf_ii},
    }};
    dev.updateDescriptorSets(ws, {});

    const vk::Pipeline dbg_p = GetOrCreateDebugPipeline(hdr_format);
    const vk::PipelineLayout dbg_pl = *debug_pipe_layout_;
    const vk::DescriptorSet dbg_ds = slot.debug_set0;
    const RtGiDebugPush dbg_pc{
        debug_mode,
        ClampRtGiIntensity(intensity),
        1.0f / float(std::max(half_w_, 1u)),
        1.0f / float(std::max(half_h_, 1u)),
        cur_frame_cam_.proj[2],
        cur_frame_cam_.proj[3],
        0u,
        0u,
    };

    scheduler_.Record([hdr_rt_view, proxy_img, proxy_restore_layout, dbg_p, dbg_pl, dbg_ds, dbg_pc,
                       width, height](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const vk::ImageMemoryBarrier2 to_att{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = proxy_restore_layout,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_att});
        }
        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo ri{
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        };
        cmdbuf.beginRendering(ri);
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, dbg_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, dbg_pl, 0u, 1u, &dbg_ds, 0u,
                                  nullptr);
        cmdbuf.pushConstants(dbg_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(dbg_pc),
                             &dbg_pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const vk::ImageMemoryBarrier2 restore{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = proxy_restore_layout,
                .image = proxy_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &restore});
        }
    });
    return true;
}

bool VkRtGiPass::ExecuteRtaoDebugBlit(vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                      vk::Image proxy_img, vk::ImageLayout proxy_restore_layout,
                                      u32 width, u32 height, vk::ImageView fallback_depth_view,
                                      vk::ImageLayout fallback_depth_layout) {
    const vk::ImageView dv = last_rtao_depth_view_ ? last_rtao_depth_view_ : fallback_depth_view;
    const vk::ImageLayout dl =
        last_rtao_depth_view_ ? last_rtao_depth_layout_ : fallback_depth_layout;
    if (!rtao_ran_this_frame_ || !initialized_ || !rtao_raw_.view || !dv || !hdr_rt_view ||
        width < 16u || height < 16u) {
        return false;
    }
    const u32 ridx = (rtao_ring_idx_ + kFramesInFlight - 1u) % kFramesInFlight;
    auto& slot = ring_[ridx];
    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorImageInfo gi_ii{
        VK_NULL_HANDLE, gi_ping_.view ? *gi_ping_.view : *fallback_tex_view_,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, dv, dl};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorImageInfo src_ii{
        VK_NULL_HANDLE, gi_src_mask_.view ? *gi_src_mask_.view : *dummy_r8ui_ro_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo ao_ii{VK_NULL_HANDLE, *rtao_raw_.view,
                                        vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo gbuf_ii{
        VK_NULL_HANDLE, gi_gbuf_[gbuf_slot_].view ? *gi_gbuf_[gbuf_slot_].view : *dummy_r8ui_ro_.view,
        vk::ImageLayout::eShaderReadOnlyOptimal};
    const std::array<vk::WriteDescriptorSet, 7> ws{{
        {.dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gi_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sl_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &src_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ao_ii},
        {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u,
         .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &gbuf_ii},
    }};
    dev.updateDescriptorSets(ws, {});

    const vk::Pipeline dbg_p = GetOrCreateDebugPipeline(hdr_format);
    const vk::PipelineLayout dbg_pl = *debug_pipe_layout_;
    const vk::DescriptorSet dbg_ds = slot.debug_set0;
    const RtGiDebugPush dbg_pc{
        5u, // Hardware RTAO Only
        1.0f,
        1.0f / float(std::max(half_w_, 1u)),
        1.0f / float(std::max(half_h_, 1u)),
        cur_frame_cam_.proj[2],
        cur_frame_cam_.proj[3],
        0u,
        0u,
    };

    scheduler_.Record([hdr_rt_view, proxy_img, proxy_restore_layout, dbg_p, dbg_pl, dbg_ds, dbg_pc,
                       width, height](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const vk::ImageMemoryBarrier2 to_att{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = proxy_restore_layout,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_att});
        }
        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo ri{
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        };
        cmdbuf.beginRendering(ri);
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, dbg_p);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, dbg_pl, 0u, 1u, &dbg_ds, 0u,
                                  nullptr);
        cmdbuf.pushConstants(dbg_pl, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(dbg_pc),
                             &dbg_pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
        if (proxy_img && proxy_restore_layout != vk::ImageLayout::eColorAttachmentOptimal) {
            const vk::ImageMemoryBarrier2 restore{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = proxy_restore_layout,
                .image = proxy_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &restore});
        }
    });
    return true;
}

VkRtGiPass::SelfTestReport VkRtGiPass::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!hw_supported_) {
        rep.skipped_no_hw_rt = true;
        rep.passed = true;
        return rep;
    }
    constexpr u32 kW = 128u;
    constexpr u32 kH = 128u;
    if (!EnsureInitialized() || !EnsureRtaoTargets(kW, kH)) {
        rep.failure_reason = "EnsureInitialized / EnsureRtaoTargets failed";
        return rep;
    }
    rep.vram_rtao_only_bytes = total_vram_bytes_;

    if (!EnsureGiTargets(kW, kH) || !EnsureFusedHitCacheTarget(kW, kH)) {
        rep.failure_reason = "EnsureGiTargets / EnsureFusedHitCacheTarget failed";
        return rep;
    }

    const vk::Device dev = instance_.GetDevice();
    const VmaAllocator alloc = instance_.GetAllocator();

    // 1. Build a real 3D test room BLAS + TLAS (back wall at z=2.5m + side wall at x=-2.0m)
    struct Vtx { float x, y, z; };
    const std::array<Vtx, 8> verts{{
        {-4.0f, 0.0f, 2.5f}, {4.0f, 0.0f, 2.5f}, {4.0f, 4.0f, 2.5f}, {-4.0f, 4.0f, 2.5f},
        {-2.0f, 0.0f, 0.0f}, {-2.0f, 0.0f, 5.0f}, {-2.0f, 4.0f, 5.0f}, {-2.0f, 4.0f, 0.0f},
    }};
    const std::array<u32, 12> indices{{
        0, 1, 2, 0, 2, 3,
        4, 5, 6, 4, 6, 7,
    }};

    auto make_buf = [&](const void* src, u64 sz, vk::BufferUsageFlags usage, const char* name) {
        OwnedBuffer b = CreateOwnedBuffer(sz, usage, name, /*host_visible=*/true);
        if (b.mapped && src) {
            std::memcpy(b.mapped, src, sz);
            if (!b.is_coherent) {
                vmaFlushAllocation(alloc, b.alloc, 0u, sz);
            }
        }
        return b;
    };
    auto get_bda = [&](VkBuffer buf) -> u64 {
        return dev.getBufferAddress({.buffer = vk::Buffer{buf}});
    };

    OwnedBuffer vb = make_buf(verts.data(), sizeof(verts),
                              vk::BufferUsageFlagBits::eStorageBuffer |
                                  vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                  vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                              "RTGI:TestVB");
    OwnedBuffer ib = make_buf(indices.data(), sizeof(indices),
                              vk::BufferUsageFlagBits::eStorageBuffer |
                                  vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                  vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                              "RTGI:TestIB");

    const vk::AccelerationStructureGeometryKHR blas_geo{
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {.triangles =
                         {
                             .vertexFormat = vk::Format::eR32G32B32Sfloat,
                             .vertexData = {.deviceAddress = get_bda(vb.handle)},
                             .vertexStride = sizeof(Vtx),
                             .maxVertex = u32(verts.size() - 1u),
                             .indexType = vk::IndexType::eUint32,
                             .indexData = {.deviceAddress = get_bda(ib.handle)},
                         }},
        .flags = vk::GeometryFlagBitsKHR::eOpaque,
    };
    const vk::AccelerationStructureBuildGeometryInfoKHR blas_bi{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &blas_geo,
    };
    const u32 prim_cnt = u32(indices.size() / 3u);
    const auto blas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, blas_bi, prim_cnt);
    OwnedBuffer blas_buf = CreateOwnedBuffer(blas_sz.accelerationStructureSize,
                                             vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                                 vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                             "RTGI:TestBlasBuf", /*host_visible=*/false);
    auto blas_h = Check<"create RT GI test BLAS">(dev.createAccelerationStructureKHRUnique({
        .buffer = vk::Buffer{blas_buf.handle},
        .size = blas_sz.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
    }));
    const u64 blas_bda = dev.getAccelerationStructureAddressKHR({.accelerationStructure = *blas_h});

    vk::AccelerationStructureInstanceKHR tlas_inst{};
    tlas_inst.transform.matrix[0][0] = 1.0f;
    tlas_inst.transform.matrix[1][1] = 1.0f;
    tlas_inst.transform.matrix[2][2] = 1.0f;
    tlas_inst.instanceCustomIndex = 0u;
    tlas_inst.mask = 0xFFu;
    tlas_inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    tlas_inst.accelerationStructureReference = blas_bda;
    OwnedBuffer inst_buf = make_buf(&tlas_inst, sizeof(tlas_inst),
                                    vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                        vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                                    "RTGI:TestInstBuf");

    const vk::AccelerationStructureGeometryKHR tlas_geo{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {.instances =
                         {
                             .arrayOfPointers = VK_FALSE,
                             .data = {.deviceAddress = get_bda(inst_buf.handle)},
                         }},
    };
    const vk::AccelerationStructureBuildGeometryInfoKHR tlas_bi{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &tlas_geo,
    };
    const u32 inst_cnt = 1u;
    const auto tlas_sz = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, tlas_bi, inst_cnt);
    OwnedBuffer tlas_buf = CreateOwnedBuffer(tlas_sz.accelerationStructureSize,
                                             vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                                 vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                             "RTGI:TestTlasBuf", /*host_visible=*/false);
    auto tlas_h = Check<"create RT GI test TLAS">(dev.createAccelerationStructureKHRUnique({
        .buffer = vk::Buffer{tlas_buf.handle},
        .size = tlas_sz.accelerationStructureSize,
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
    }));
    const u64 scratch_sz = std::max(blas_sz.buildScratchSize, tlas_sz.buildScratchSize) + 512u;
    OwnedBuffer scratch_buf = CreateOwnedBuffer(scratch_sz,
                                                vk::BufferUsageFlagBits::eStorageBuffer |
                                                    vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                                "RTGI:TestScratch", /*host_visible=*/false);
    const u64 scratch_addr = (get_bda(scratch_buf.handle) + 255ull) & ~255ull;

    scheduler_.Record([blas_geo, tlas_geo, blas = *blas_h, tlas = *tlas_h, scratch_addr,
                       prim_cnt](vk::CommandBuffer cmdbuf) {
        vk::AccelerationStructureBuildGeometryInfoKHR bb{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = blas,
            .geometryCount = 1u,
            .pGeometries = &blas_geo,
            .scratchData = {.deviceAddress = scratch_addr},
        };
        const vk::AccelerationStructureBuildRangeInfoKHR br{.primitiveCount = prim_cnt};
        const auto* brp = &br;
        cmdbuf.buildAccelerationStructuresKHR(1u, &bb, &brp);
        const vk::MemoryBarrier2 mb{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb});
        vk::AccelerationStructureBuildGeometryInfoKHR tb{
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = tlas,
            .geometryCount = 1u,
            .pGeometries = &tlas_geo,
            .scratchData = {.deviceAddress = scratch_addr},
        };
        const vk::AccelerationStructureBuildRangeInfoKHR tr{.primitiveCount = 1u};
        const auto* trp = &tr;
        cmdbuf.buildAccelerationStructuresKHR(1u, &tb, &trp);
        const vk::MemoryBarrier2 mb2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb2});
    });

    RtInstanceMeta meta{};
    meta.vb_bda = get_bda(vb.handle);
    meta.ib_bda = get_bda(ib.handle);
    meta.vb_stride = sizeof(Vtx);
    meta.flags = kRtMetaFlagIndexU32 | kRtMetaFlagCullNone;
    meta.max_vertex = u32(verts.size() - 1u);
    OwnedBuffer meta_buf = make_buf(&meta, sizeof(meta), vk::BufferUsageFlagBits::eStorageBuffer,
                                    "RTGI:TestMeta");

    GpuClusteredLight light{};
    light.pos_world_inv_r2[0] = -1.0f;
    light.pos_world_inv_r2[1] = 1.2f;
    light.pos_world_inv_r2[2] = 1.5f;
    light.pos_world_inv_r2[3] = 1.0f / (12.0f * 12.0f);
    light.diff_color_spec_exp[0] = 6.0f;
    light.diff_color_spec_exp[1] = 2.4f;
    light.diff_color_spec_exp[2] = 0.6f;
    light.diff_color_spec_exp[3] = 16.0f;
    OwnedBuffer lights_buf = make_buf(&light, sizeof(light),
                                      vk::BufferUsageFlagBits::eStorageBuffer, "RTGI:TestLights");

    std::array<float, 72> dir_data{};
    dir_data[0] = 0.2f; dir_data[1] = 0.85f; dir_data[2] = -0.48f;
    dir_data[16] = 0.9f; dir_data[17] = 1.05f; dir_data[18] = 1.4f;
    OwnedBuffer dir_buf = make_buf(dir_data.data(), sizeof(dir_data),
                                   vk::BufferUsageFlagBits::eStorageBuffer, "RTGI:TestDir");

    OwnedImage t_hdr = CreateOwnedImage(kW, kH, 1u, vk::Format::eR16G16B16A16Sfloat, "RTGI:TestHdr",
                                        vk::ImageUsageFlagBits::eColorAttachment);
    OwnedImage t_depth = CreateOwnedImage(kW, kH, 1u, vk::Format::eR32Sfloat, "RTGI:TestDepth");
    OwnedImage t_norm = CreateOwnedImage(kW, kH, 1u, vk::Format::eR8G8B8A8Unorm, "RTGI:TestNorm");
    OwnedImage t_g0 = CreateOwnedImage(kW, kH, 1u, vk::Format::eR8G8B8A8Unorm, "RTGI:TestG0");
    OwnedImage t_ao_r8 = CreateOwnedImage(kW, kH, 1u, vk::Format::eR8Unorm, "RTAO:TestDstR8",
                                          vk::ImageUsageFlagBits::eTransferSrc);

    const float p_z = 1.0f;
    const float p_w = -0.1f;
    std::vector<float> depth_px(kW * kH, 0.99999f);
    std::vector<u32> norm_px(kW * kH, 0xFF80FF80u);
    std::vector<u32> g0_px(kW * kH, 0x00303030u);
    for (u32 y = 0u; y < kH; ++y) {
        const float z_lin = 4.35f - (float(y) / float(kH - 1u)) * 2.65f;
        const float d_raw = p_z + p_w / z_lin;
        for (u32 x = 0u; x < kW; ++x) {
            depth_px[y * kW + x] = d_raw;
        }
    }
    OwnedBuffer st_depth = make_buf(depth_px.data(), depth_px.size() * sizeof(float),
                                    vk::BufferUsageFlagBits::eTransferSrc, "RTGI:StDepth");
    OwnedBuffer st_norm = make_buf(norm_px.data(), norm_px.size() * sizeof(u32),
                                   vk::BufferUsageFlagBits::eTransferSrc, "RTGI:StNorm");
    OwnedBuffer st_g0 = make_buf(g0_px.data(), g0_px.size() * sizeof(u32),
                                 vk::BufferUsageFlagBits::eTransferSrc, "RTGI:StG0");

    scheduler_.Record([hi = t_hdr.img.image, di = t_depth.img.image, ni = t_norm.img.image,
                       g0i = t_g0.img.image, aoi = t_ao_r8.img.image, sd = st_depth.handle,
                       sn = st_norm.handle, s0 = st_g0.handle](vk::CommandBuffer cmd) {
        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        auto to_dst = [&](vk::Image im) {
            return vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = im,
                .subresourceRange = rng,
            };
        };
        const std::array<vk::ImageMemoryBarrier2, 4> b0{to_dst(hi), to_dst(di), to_dst(ni), to_dst(g0i)};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(b0.size()),
                              .pImageMemoryBarriers = b0.data()});
        const vk::ClearColorValue hclr{std::array<float, 4>{0.15f, 0.16f, 0.20f, 1.0f}};
        cmd.clearColorImage(hi, vk::ImageLayout::eTransferDstOptimal, hclr, rng);
        const vk::BufferImageCopy bic{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .imageExtent = {kW, kH, 1u},
        };
        cmd.copyBufferToImage(vk::Buffer{sd}, di, vk::ImageLayout::eTransferDstOptimal, 1u, &bic);
        cmd.copyBufferToImage(vk::Buffer{sn}, ni, vk::ImageLayout::eTransferDstOptimal, 1u, &bic);
        cmd.copyBufferToImage(vk::Buffer{s0}, g0i, vk::ImageLayout::eTransferDstOptimal, 1u, &bic);
        auto to_ro = [&](vk::Image im) {
            return vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = im,
                .subresourceRange = rng,
            };
        };
        const std::array<vk::ImageMemoryBarrier2, 5> b1{
            to_ro(hi), to_ro(di), to_ro(ni), to_ro(g0i),
            vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = aoi,
                .subresourceRange = rng,
            },
        };
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(b1.size()),
                              .pImageMemoryBarriers = b1.data()});
    });

    CameraMotion::SsrCameraSnapshot cam{};
    cam.valid = true;
    cam.view = {1, 0, 0, 0, 0, 1, 0, -0.2f, 0, 0, 1, 2.0f};
    cam.inv_view = {1, 0, 0, 0, 0, 1, 0, 0.2f, 0, 0, 1, -2.0f};
    cam.proj = {1.0f, -1.0f, p_z, p_w};

    // Run 3 iterations:
    //   iter 0: Standalone RT-GI Medium (checkerboard primary rays)
    //   iter 1: Standalone RT-GI High (full half-res primary rays)
    //   iter 2: Fused Hardware RTAO (writes R8Unorm + RG32Uint hit cache) -> RT-GI High (0 primary rays!)
    for (u32 iter = 0u; iter < 3u; ++iter) {
        const bool is_high = (iter >= 1u);
        const bool is_fused = (iter == 2u);
        ++frame_idx_;
        gbuf_slot_ ^= 1u;
        gi_hist_slot_ ^= 1u;
        if (is_fused) {
            rtao_hist_slot_ ^= 1u;
        }
        const u32 cur_g = gbuf_slot_;
        const u32 prev_g = gbuf_slot_ ^ 1u;
        const u32 cur_h = gi_hist_slot_;
        const u32 prev_h = gi_hist_slot_ ^ 1u;
        const u32 cur_r = rtao_hist_slot_;
        const u32 prev_r = rtao_hist_slot_ ^ 1u;
        auto& slot = ring_[iter % kFramesInFlight];

        const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo sl_ii{*samp_linear_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo hdr_ro{VK_NULL_HANDLE, *t_hdr.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, *t_depth.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, *t_norm.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g0_ii{VK_NULL_HANDLE, *t_g0.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo ao_dst_g{VK_NULL_HANDLE, *t_ao_r8.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rad_all{VK_NULL_HANDLE, *rad_pyramid_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo raw_g{VK_NULL_HANDLE, *gi_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo raw_r{VK_NULL_HANDLE, *gi_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo ping_g{VK_NULL_HANDLE, *gi_ping_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo src_g{VK_NULL_HANDLE, *gi_src_mask_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo hit_g{VK_NULL_HANDLE, *gi_hit_cache_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo hit_ro{
            VK_NULL_HANDLE, is_fused ? *gi_hit_cache_.view : *dummy_rg32ui_ro_.view,
            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo gbraw_g{VK_NULL_HANDLE, *gi_gbuf_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo gbraw_r{VK_NULL_HANDLE, *gi_gbuf_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo h_cg{VK_NULL_HANDLE, *gi_hist_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo h_cr{VK_NULL_HANDLE, *gi_hist_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo h_pr{VK_NULL_HANDLE, *gi_hist_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo m_cg{VK_NULL_HANDLE, *gi_moments_[cur_h].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo m_cr{VK_NULL_HANDLE, *gi_moments_[cur_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo m_pr{VK_NULL_HANDLE, *gi_moments_[prev_h].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g_cg{VK_NULL_HANDLE, *gi_gbuf_[cur_g].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo g_cr{VK_NULL_HANDLE, *gi_gbuf_[cur_g].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo g_pr{VK_NULL_HANDLE, *gi_gbuf_[prev_g].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rraw_g{VK_NULL_HANDLE, *rtao_raw_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rraw_r{VK_NULL_HANDLE, *rtao_raw_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rping_g{VK_NULL_HANDLE, *rtao_ping_.view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rping_r{VK_NULL_HANDLE, *rtao_ping_.view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rh_cg{VK_NULL_HANDLE, *rtao_hist_[cur_r].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rh_cr{VK_NULL_HANDLE, *rtao_hist_[cur_r].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rh_pr{VK_NULL_HANDLE, *rtao_hist_[prev_r].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rg_cg{VK_NULL_HANDLE, *rtao_gbuf_[cur_r].view, vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo rg_cr{VK_NULL_HANDLE, *rtao_gbuf_[cur_r].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo rg_pr{VK_NULL_HANDLE, *rtao_gbuf_[prev_r].view, vk::ImageLayout::eShaderReadOnlyOptimal};

        std::array<vk::DescriptorImageInfo, kPyramidMips> rm{};
        for (u32 m = 0u; m < kPyramidMips; ++m) {
            rm[m] = {VK_NULL_HANDLE, *rad_pyramid_.mip_views[m], vk::ImageLayout::eGeneral};
        }
        const vk::AccelerationStructureKHR tlas_raw = *tlas_h;
        const vk::WriteDescriptorSetAccelerationStructureKHR as_w{
            .accelerationStructureCount = 1u, .pAccelerationStructures = &tlas_raw};
        const vk::DescriptorBufferInfo meta_bi{vk::Buffer{meta_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo tubo_bi{vk::Buffer{slot.trace_ubo.handle}, 0u, sizeof(RtGiTraceUbo)};
        const vk::DescriptorBufferInfo dubo_bi{vk::Buffer{slot.denoise_ubo.handle}, 0u, sizeof(RtGiDenoiseUbo)};
        const vk::DescriptorBufferInfo rtubo_bi{vk::Buffer{slot.rtao_trace_ubo.handle}, 0u, sizeof(RtRtaoTraceUbo)};
        const vk::DescriptorBufferInfo rdubo_bi{vk::Buffer{slot.rtao_denoise_ubo.handle}, 0u, sizeof(RtGiDenoiseUbo)};
        const vk::DescriptorBufferInfo lights_bi{vk::Buffer{lights_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo dir_bi{vk::Buffer{dir_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo dum_bi{vk::Buffer{dummy_ssbo_.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u, sizeof(RtGiGpuCounters)};
        const vk::DescriptorBufferInfo rst_bi{vk::Buffer{slot.rtao_stats_buf.handle}, 0u, sizeof(RtRtaoGpuCounters)};

        const vk::DescriptorSet set2_ds =
            (bindless_ && bindless_->IsAvailable() && bindless_->DescriptorSet())
                ? bindless_->DescriptorSet()
                : fallback_set2_;
        const u32 hgx = (half_w_ + 7u) >> 3u;
        const u32 hgy = (half_h_ + 7u) >> 3u;
        const u32 fgx = (kW + 7u) >> 3u;
        const u32 fgy = (kH + 7u) >> 3u;

        // If fused iteration, run full Hardware RTAO stage first (populates `t_ao_r8` + `gi_hit_cache_`)!
        if (is_fused) {
            RtRtaoTraceUbo rt_ubo{};
            std::memcpy(rt_ubo.cur_inv_view_row0, &cam.inv_view[0], 16u);
            std::memcpy(rt_ubo.cur_inv_view_row1, &cam.inv_view[4], 16u);
            std::memcpy(rt_ubo.cur_inv_view_row2, &cam.inv_view[8], 16u);
            std::memcpy(rt_ubo.cur_proj, cam.proj.data(), 16u);
            rt_ubo.cur_jitter_inv_half[2] = 1.0f / float(half_w_);
            rt_ubo.cur_jitter_inv_half[3] = 1.0f / float(half_h_);
            rt_ubo.inv_full_ranges[0] = 1.0f / float(kW);
            rt_ubo.inv_full_ranges[1] = 1.0f / float(kH);
            rt_ubo.inv_full_ranges[2] = kRtGiDefaultAoRadiusM;
            rt_ubo.inv_full_ranges[3] = kRtGiDefaultMaxDistHighM;
            rt_ubo.dims[0] = half_w_;
            rt_ubo.dims[1] = half_h_;
            rt_ubo.dims[2] = kW;
            rt_ubo.dims[3] = kH;
            rt_ubo.params[0] = kRtRtaoTraceFlagSaveGiHit | kRtRtaoTraceFlagGiFullHalfRes;
            rt_ubo.params[1] = frame_idx_;
            rt_ubo.params[2] = frame_idx_ & 1u;
            rt_ubo.tunings[0] = 0.006f;
            rt_ubo.tunings[1] = 0.0020f;
            rt_ubo.tunings[2] = 2.2f;
            std::memcpy(slot.rtao_trace_ubo.mapped, &rt_ubo, sizeof(rt_ubo));

            RtGiDenoiseUbo rd_ubo{};
            rd_ubo.reproject_row0[0] = 1.0f;
            rd_ubo.reproject_row1[1] = 1.0f;
            rd_ubo.reproject_row2[2] = 1.0f;
            std::memcpy(rd_ubo.cur_proj, cam.proj.data(), 16u);
            std::memcpy(rd_ubo.prev_proj, cam.proj.data(), 16u);
            rd_ubo.dims[0] = kW;
            rd_ubo.dims[1] = kH;
            rd_ubo.dims[2] = kW;
            rd_ubo.dims[3] = kH;
            rd_ubo.ctrl[0] = 0u;
            rd_ubo.ctrl[1] = frame_idx_;
            const float mh = 12.0f;
            std::memcpy(&rd_ubo.ctrl[3], &mh, sizeof(float));
            rd_ubo.atrous[0] = 2.0f; rd_ubo.atrous[1] = 10.0f; rd_ubo.atrous[2] = 0.025f; rd_ubo.atrous[3] = 0.55f;
            rd_ubo.inv_dims[0] = 1.0f / float(kW);
            rd_ubo.inv_dims[1] = 1.0f / float(kH);
            rd_ubo.inv_dims[2] = 1.0f / float(kW);
            rd_ubo.inv_dims[3] = 1.0f / float(kH);
            std::memcpy(slot.rtao_denoise_ubo.mapped, &rd_ubo, sizeof(rd_ubo));

            std::array<vk::WriteDescriptorSet, 48> rws{};
            u32 rn = 0u;
            auto rpi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorImageInfo* ii) {
                rws[rn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
            };
            auto rpb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorBufferInfo* bi) {
                rws[rn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
            };
            rws[rn++] = {.pNext = &as_w, .dstSet = slot.rtao_trace_set0, .dstBinding = 0u,
                         .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
            rpb(slot.rtao_trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
            rpb(slot.rtao_trace_set0, 2u, vk::DescriptorType::eUniformBuffer, &rtubo_bi);
            rpi(slot.rtao_trace_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
            rpi(slot.rtao_trace_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
            rpi(slot.rtao_trace_set0, 5u, vk::DescriptorType::eSampler, &sp_ii);
            rpi(slot.rtao_trace_set0, 6u, vk::DescriptorType::eStorageImage, &rraw_g);
            rpi(slot.rtao_trace_set0, 7u, vk::DescriptorType::eStorageImage, &hit_g);
            rpb(slot.rtao_trace_set0, 8u, vk::DescriptorType::eStorageBuffer, &rst_bi);

            rpb(slot.rtao_temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &rdubo_bi);
            rpi(slot.rtao_temporal_set0, 1u, vk::DescriptorType::eSampledImage, &rraw_r);
            rpi(slot.rtao_temporal_set0, 2u, vk::DescriptorType::eSampledImage, &rh_pr);
            rpi(slot.rtao_temporal_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
            rpi(slot.rtao_temporal_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
            rpi(slot.rtao_temporal_set0, 5u, vk::DescriptorType::eSampledImage, &rg_pr);
            rpi(slot.rtao_temporal_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
            rpi(slot.rtao_temporal_set0, 7u, vk::DescriptorType::eStorageImage, &rh_cg);
            rpi(slot.rtao_temporal_set0, 8u, vk::DescriptorType::eStorageImage, &rg_cg);
            rpi(slot.rtao_temporal_set0, 9u, vk::DescriptorType::eSampledImage, &rg_pr);

            rpb(slot.rtao_atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &rdubo_bi);
            rpi(slot.rtao_atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &rh_cr);
            rpi(slot.rtao_atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &rping_r);
            rpi(slot.rtao_atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &rg_cr);
            rpi(slot.rtao_atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_ii);
            rpi(slot.rtao_atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &rraw_g);
            rpi(slot.rtao_atrous_set0[0], 6u, vk::DescriptorType::eStorageImage, &ao_dst_g);

            rpb(slot.rtao_atrous_set0[1], 0u, vk::DescriptorType::eUniformBuffer, &rdubo_bi);
            rpi(slot.rtao_atrous_set0[1], 1u, vk::DescriptorType::eSampledImage, &rh_cr);
            rpi(slot.rtao_atrous_set0[1], 2u, vk::DescriptorType::eSampledImage, &rraw_r);
            rpi(slot.rtao_atrous_set0[1], 3u, vk::DescriptorType::eSampledImage, &rg_cr);
            rpi(slot.rtao_atrous_set0[1], 4u, vk::DescriptorType::eSampler, &sp_ii);
            rpi(slot.rtao_atrous_set0[1], 5u, vk::DescriptorType::eStorageImage, &rping_g);
            rpi(slot.rtao_atrous_set0[1], 6u, vk::DescriptorType::eStorageImage, &ao_dst_g);

            rpb(slot.rtao_atrous_set0[2], 0u, vk::DescriptorType::eUniformBuffer, &rdubo_bi);
            rpi(slot.rtao_atrous_set0[2], 1u, vk::DescriptorType::eSampledImage, &rh_cr);
            rpi(slot.rtao_atrous_set0[2], 2u, vk::DescriptorType::eSampledImage, &rping_r);
            rpi(slot.rtao_atrous_set0[2], 3u, vk::DescriptorType::eSampledImage, &rg_cr);
            rpi(slot.rtao_atrous_set0[2], 4u, vk::DescriptorType::eSampler, &sp_ii);
            rpi(slot.rtao_atrous_set0[2], 5u, vk::DescriptorType::eStorageImage, &rraw_g);
            rpi(slot.rtao_atrous_set0[2], 6u, vk::DescriptorType::eStorageImage, &ao_dst_g);

            dev.updateDescriptorSets(rn, rws.data(), 0u, nullptr);

            const std::array<vk::DescriptorSet, 3> rt_sets{slot.rtao_trace_set0, empty_set1_, set2_ds};
            const u32 tgx = (half_w_ + 7u) >> 3u;
            const u32 tgy = (half_h_ + 7u) >> 3u;
            rtao_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            rtao_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            rtao_hist_[cur_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            rtao_hist_[prev_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            rtao_gbuf_[cur_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            rtao_gbuf_[prev_r].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            gi_hit_cache_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;

            scheduler_.Record([rst_h = vk::Buffer{slot.rtao_stats_buf.handle},
                               rraw_i = rtao_raw_.img.image, rping_i = rtao_ping_.img.image,
                               rhc_i = rtao_hist_[cur_r].img.image, rhp_i = rtao_hist_[prev_r].img.image,
                               rgc_i = rtao_gbuf_[cur_r].img.image, rgp_i = rtao_gbuf_[prev_r].img.image,
                               hit_i = gi_hit_cache_.img.image,
                               tr_p = *rtao_trace_fused_pipe_, tr_pl = *rtao_trace_pipe_layout_, rt_sets,
                               tp_p = *rtao_temporal_pipe_, tp_pl = *rtao_temporal_pipe_layout_, tp_ds = slot.rtao_temporal_set0,
                               at_p = *rtao_atrous_pipe_, at_pl = *rtao_atrous_pipe_layout_, at_ds = slot.rtao_atrous_set0,
                               tgx, tgy, fgx, fgy](vk::CommandBuffer cmd) {
                const auto cs = vk::PipelineStageFlagBits2::eComputeShader;
                const auto wr = vk::AccessFlagBits2::eShaderStorageWrite;
                const auto rd = vk::AccessFlagBits2::eShaderSampledRead;
                const vk::ImageSubresourceRange one{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
                cmd.fillBuffer(rst_h, 0u, sizeof(RtRtaoGpuCounters), 0u);
                const vk::BufferMemoryBarrier2 sb{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = cs,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | wr,
                    .buffer = rst_h,
                    .size = sizeof(RtRtaoGpuCounters),
                };
                const std::array<vk::ImageMemoryBarrier2, 5> b0{{
                    MakeImgBarrier(rraw_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, cs, wr),
                    MakeImgBarrier(hit_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, cs, wr),
                    MakeImgBarrier(rhp_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rgp_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rping_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                }};
                cmd.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &sb,
                                      .imageMemoryBarrierCount = u32(b0.size()), .pImageMemoryBarriers = b0.data()});

                cmd.bindPipeline(vk::PipelineBindPoint::eCompute, tr_p);
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tr_pl, 0u, u32(rt_sets.size()), rt_sets.data(), 0u, nullptr);
                cmd.dispatch(tgx, tgy, 1u);

                const std::array<vk::ImageMemoryBarrier2, 4> b1{{
                    MakeImgBarrier(rraw_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(hit_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rhc_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, cs, wr),
                    MakeImgBarrier(rgc_i, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, cs, wr),
                }};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(b1.size()), .pImageMemoryBarriers = b1.data()});

                cmd.bindPipeline(vk::PipelineBindPoint::eCompute, tp_p);
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, tp_pl, 0u, 1u, &tp_ds, 0u, nullptr);
                cmd.dispatch(fgx, fgy, 1u);

                const std::array<vk::ImageMemoryBarrier2, 3> b2{{
                    MakeImgBarrier(rhc_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rgc_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rraw_i, one, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs, wr),
                }};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(b2.size()), .pImageMemoryBarriers = b2.data()});

                cmd.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);
                const RtRtaoAtrousPush p0{1, 0u, 0u, 1.0f};
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[0], 0u, nullptr);
                cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p0), &p0);
                cmd.dispatch(fgx, fgy, 1u);

                const std::array<vk::ImageMemoryBarrier2, 2> b3{{
                    MakeImgBarrier(rraw_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rping_i, one, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs, wr),
                }};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = b3.data()});
                const RtRtaoAtrousPush p1{2, 1u, 0u, 1.0f};
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[1], 0u, nullptr);
                cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p1), &p1);
                cmd.dispatch(fgx, fgy, 1u);

                const std::array<vk::ImageMemoryBarrier2, 2> b3b{{
                    MakeImgBarrier(rping_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                    MakeImgBarrier(rraw_i, one, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, cs, wr),
                }};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = b3b.data()});
                const RtRtaoAtrousPush p2{3, 2u, 1u, 1.0f};
                cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds[2], 0u, nullptr);
                cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p2), &p2);
                cmd.dispatch(fgx, fgy, 1u);

                const vk::ImageMemoryBarrier2 b4 =
                    MakeImgBarrier(rraw_i, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b4});
            });
        }

        // Now run RT-GI stage (standalone on iter 0/1, fused 0-primary-ray on iter 2!)
        RtGiTraceUbo tubo{};
        std::memcpy(tubo.cur_inv_view_row0, &cam.inv_view[0], 16u);
        std::memcpy(tubo.cur_inv_view_row1, &cam.inv_view[4], 16u);
        std::memcpy(tubo.cur_inv_view_row2, &cam.inv_view[8], 16u);
        std::memcpy(tubo.cur_view_row0, &cam.view[0], 16u);
        std::memcpy(tubo.cur_view_row1, &cam.view[4], 16u);
        std::memcpy(tubo.cur_view_row2, &cam.view[8], 16u);
        std::memcpy(tubo.cur_proj, cam.proj.data(), 16u);
        tubo.cur_jitter_inv_half[2] = 1.0f / float(half_w_);
        tubo.cur_jitter_inv_half[3] = 1.0f / float(half_h_);
        tubo.dims[0] = half_w_;
        tubo.dims[1] = half_h_;
        tubo.dims[2] = kW;
        tubo.dims[3] = kH;
        u32 tf = kRtGiTraceFlagHasDirLight | kRtGiTraceFlagHasClusterLights | kRtGiTraceFlagMoonShadowRay;
        if (is_high) {
            tf |= kRtGiTraceFlagFullHalfRes;
        }
        if (is_fused) {
            tf |= kRtGiTraceFlagUseCachedGiHit;
        }
        tubo.params0[0] = tf;
        tubo.params0[1] = frame_idx_;
        tubo.params0[2] = 1u;
        tubo.params0[3] = 0u;
        tubo.params1[1] = kPyramidMips - 1u;
        tubo.params1[2] = 32u;
        tubo.params1[3] = frame_idx_ & 1u;
        tubo.tunings[0] = kRtGiDefaultAoRadiusM;
        tubo.tunings[1] = kRtGiDefaultMaxDistHighM;
        tubo.tunings[2] = 0.72f;
        tubo.tunings[3] = 4.0f;
        tubo.prev_inv_dims[0] = 1.0f / float(kW);
        tubo.prev_inv_dims[1] = 1.0f / float(kH);
        tubo.prev_inv_dims[2] = 1.25f;
        std::memcpy(slot.trace_ubo.mapped, &tubo, sizeof(tubo));

        RtGiDenoiseUbo dubo{};
        dubo.reproject_row0[0] = 1.0f;
        dubo.reproject_row1[1] = 1.0f;
        dubo.reproject_row2[2] = 1.0f;
        std::memcpy(dubo.cur_proj, cam.proj.data(), 16u);
        std::memcpy(dubo.prev_proj, cam.proj.data(), 16u);
        dubo.dims[0] = half_w_;
        dubo.dims[1] = half_h_;
        dubo.dims[2] = kW;
        dubo.dims[3] = kH;
        dubo.ctrl[0] = (iter > 0u ? kRtGiDenoiseFlagHistValid : 0u) |
                       (is_high ? kRtGiDenoiseFlagFullHalfRes : 0u);
        dubo.ctrl[1] = frame_idx_ & 1u;
        const float mh = 16.0f;
        std::memcpy(&dubo.ctrl[3], &mh, sizeof(float));
        dubo.atrous[0] = 2.4f; dubo.atrous[1] = 8.0f; dubo.atrous[2] = 0.08f; dubo.atrous[3] = 0.35f;
        dubo.inv_dims[0] = 1.0f / float(half_w_);
        dubo.inv_dims[1] = 1.0f / float(half_h_);
        dubo.inv_dims[2] = 1.0f / float(kW);
        dubo.inv_dims[3] = 1.0f / float(kH);
        std::memcpy(slot.denoise_ubo.mapped, &dubo, sizeof(dubo));

        std::array<vk::WriteDescriptorSet, 64> ws{};
        u32 wn = 0u;
        auto pi = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorImageInfo* ii) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pImageInfo = ii};
        };
        auto pb = [&](vk::DescriptorSet ds, u32 b, vk::DescriptorType t, const vk::DescriptorBufferInfo* bi) {
            ws[wn++] = {.dstSet = ds, .dstBinding = b, .descriptorCount = 1u, .descriptorType = t, .pBufferInfo = bi};
        };
        pi(slot.rad_set0, 0u, vk::DescriptorType::eSampledImage, &hdr_ro);
        pi(slot.rad_set0, 1u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.rad_set0, 2u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.rad_set0, 3u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.rad_set0, 4u, vk::DescriptorType::eSampler, &sl_ii);
        for (u32 m = 0u; m < kPyramidMips; ++m) pi(slot.rad_set0, 5u + m, vk::DescriptorType::eStorageImage, &rm[m]);
        pi(slot.rad_set0, 9u, vk::DescriptorType::eStorageImage, &gbraw_g);

        ws[wn++] = {.pNext = &as_w, .dstSet = slot.trace_set0, .dstBinding = 0u, .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eAccelerationStructureKHR};
        pb(slot.trace_set0, 1u, vk::DescriptorType::eStorageBuffer, &meta_bi);
        pb(slot.trace_set0, 2u, vk::DescriptorType::eUniformBuffer, &tubo_bi);
        pi(slot.trace_set0, 3u, vk::DescriptorType::eSampledImage, &dep_ii);
        pi(slot.trace_set0, 4u, vk::DescriptorType::eSampledImage, &nrm_ii);
        pi(slot.trace_set0, 5u, vk::DescriptorType::eSampledImage, &g0_ii);
        pi(slot.trace_set0, 6u, vk::DescriptorType::eSampledImage, &rad_all);
        pi(slot.trace_set0, 7u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.trace_set0, 8u, vk::DescriptorType::eSampler, &sl_ii);
        pb(slot.trace_set0, 9u, vk::DescriptorType::eStorageBuffer, &lights_bi);
        pb(slot.trace_set0, 10u, vk::DescriptorType::eStorageBuffer, &dir_bi);
        pb(slot.trace_set0, 11u, vk::DescriptorType::eStorageBuffer, &dum_bi);
        pi(slot.trace_set0, 12u, vk::DescriptorType::eStorageImage, &raw_g);
        pb(slot.trace_set0, 13u, vk::DescriptorType::eStorageBuffer, &st_bi);
        pi(slot.trace_set0, 14u, vk::DescriptorType::eSampledImage, &hit_ro);
        pi(slot.trace_set0, 15u, vk::DescriptorType::eStorageImage, &src_g);

        pb(slot.temporal_set0, 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
        pi(slot.temporal_set0, 1u, vk::DescriptorType::eSampledImage, &raw_r);
        pi(slot.temporal_set0, 2u, vk::DescriptorType::eSampledImage, &h_pr);
        pi(slot.temporal_set0, 3u, vk::DescriptorType::eSampledImage, &m_pr);
        pi(slot.temporal_set0, 4u, vk::DescriptorType::eSampledImage, &gbraw_r);
        pi(slot.temporal_set0, 5u, vk::DescriptorType::eSampledImage, &g_pr);
        pi(slot.temporal_set0, 6u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.temporal_set0, 7u, vk::DescriptorType::eSampler, &sl_ii);
        pi(slot.temporal_set0, 8u, vk::DescriptorType::eStorageImage, &h_cg);
        pi(slot.temporal_set0, 9u, vk::DescriptorType::eStorageImage, &m_cg);
        pi(slot.temporal_set0, 10u, vk::DescriptorType::eStorageImage, &g_cg);
        pi(slot.temporal_set0, 11u, vk::DescriptorType::eSampledImage, &g_pr);

        pb(slot.atrous_set0[0], 0u, vk::DescriptorType::eUniformBuffer, &dubo_bi);
        pi(slot.atrous_set0[0], 1u, vk::DescriptorType::eSampledImage, &h_cr);
        pi(slot.atrous_set0[0], 2u, vk::DescriptorType::eSampledImage, &m_cr);
        pi(slot.atrous_set0[0], 3u, vk::DescriptorType::eSampledImage, &g_cr);
        pi(slot.atrous_set0[0], 4u, vk::DescriptorType::eSampler, &sp_ii);
        pi(slot.atrous_set0[0], 5u, vk::DescriptorType::eStorageImage, &ping_g);

        dev.updateDescriptorSets(wn, ws.data(), 0u, nullptr);

        const std::array<vk::DescriptorSet, 3> tsets{slot.trace_set0, empty_set1_, set2_ds};
        const RtGiPrePush pre_pc{half_w_, half_h_, p_z, p_w, 14.0f, 0u, 0u, 0u};
        const bool need_prime = (iter == 0u);
        const vk::ImageLayout rad_old = rad_pyramid_.layout;
        const vk::ImageLayout raw_old = gi_raw_.layout;
        const vk::ImageLayout ping_old = gi_ping_.layout;
        const vk::ImageLayout src_old = gi_src_mask_.layout;
        const vk::ImageLayout gbraw_old = gi_gbuf_raw_.layout;
        const vk::ImageLayout hcur_old = gi_hist_[cur_h].layout;
        const vk::ImageLayout mcur_old = gi_moments_[cur_h].layout;
        const vk::ImageLayout gcur_old = gi_gbuf_[cur_g].layout;
        rad_pyramid_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_ping_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_src_mask_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_gbuf_raw_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_hist_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_moments_[cur_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        gi_gbuf_[cur_g].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        if (need_prime) {
            gi_hist_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            gi_moments_[prev_h].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            gi_gbuf_[prev_g].layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        }

        scheduler_.Record([stats_h = vk::Buffer{slot.stats_buf.handle}, need_prime,
                           rad_img = rad_pyramid_.img.image, raw_img = gi_raw_.img.image,
                           ping_img = gi_ping_.img.image, src_img = gi_src_mask_.img.image,
                           gbraw_img = gi_gbuf_raw_.img.image,
                           hcur_img = gi_hist_[cur_h].img.image, hprv_img = gi_hist_[prev_h].img.image,
                           mcur_img = gi_moments_[cur_h].img.image, mprv_img = gi_moments_[prev_h].img.image,
                           gcur_img = gi_gbuf_[cur_g].img.image, gprv_img = gi_gbuf_[prev_g].img.image,
                           rad_old, raw_old, ping_old, src_old, gbraw_old, hcur_old, mcur_old, gcur_old,
                           rad_p = *rad_pipe_, rad_pl = *rad_pipe_layout_, rad_ds = slot.rad_set0,
                           trace_p = *trace_pipe_, trace_pl = *trace_pipe_layout_, tsets,
                           temp_p = *temporal_pipe_, temp_pl = *temporal_pipe_layout_, temp_ds = slot.temporal_set0,
                           at_p = *atrous_pipe_, at_pl = *atrous_pipe_layout_, at_ds = slot.atrous_set0[0],
                           pre_pc, hgx, hgy](vk::CommandBuffer cmd) {
            const auto cs = vk::PipelineStageFlagBits2::eComputeShader;
            const auto wr = vk::AccessFlagBits2::eShaderStorageWrite;
            const auto rd = vk::AccessFlagBits2::eShaderSampledRead;
            const vk::ImageSubresourceRange one{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageSubresourceRange pyr{vk::ImageAspectFlagBits::eColor, 0u, kPyramidMips, 0u, 1u};
            cmd.fillBuffer(stats_h, 0u, sizeof(RtGiGpuCounters), 0u);
            const vk::BufferMemoryBarrier2 sb{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = cs,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | wr,
                .buffer = stats_h,
                .size = sizeof(RtGiGpuCounters),
            };
            std::array<vk::ImageMemoryBarrier2, 7> b0{};
            u32 n0 = 0u;
            b0[n0++] = MakeImgBarrier(rad_img, pyr, rad_old, vk::ImageLayout::eGeneral, cs, wr);
            b0[n0++] = MakeImgBarrier(gbraw_img, one, gbraw_old, vk::ImageLayout::eGeneral, cs, wr);
            b0[n0++] = MakeImgBarrier(raw_img, one, raw_old, vk::ImageLayout::eGeneral, cs, wr);
            b0[n0++] = MakeImgBarrier(src_img, one, src_old, vk::ImageLayout::eGeneral, cs, wr);
            if (need_prime) {
                b0[n0++] = MakeImgBarrier(hprv_img, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
                b0[n0++] = MakeImgBarrier(mprv_img, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
                b0[n0++] = MakeImgBarrier(gprv_img, one, vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
            }
            cmd.pipelineBarrier2({.bufferMemoryBarrierCount = 1u, .pBufferMemoryBarriers = &sb,
                                  .imageMemoryBarrierCount = n0, .pImageMemoryBarriers = b0.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, rad_p);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, rad_pl, 0u, 1u, &rad_ds, 0u, nullptr);
            cmd.pushConstants(rad_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pre_pc), &pre_pc);
            cmd.dispatch(hgx, hgy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 2> b1{
                MakeImgBarrier(rad_img, pyr, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(gbraw_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = b1.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, trace_p);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, trace_pl, 0u, u32(tsets.size()), tsets.data(), 0u, nullptr);
            cmd.dispatch(hgx, hgy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 5> b2{
                MakeImgBarrier(raw_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(src_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(hcur_img, one, hcur_old, vk::ImageLayout::eGeneral, cs, wr),
                MakeImgBarrier(mcur_img, one, mcur_old, vk::ImageLayout::eGeneral, cs, wr),
                MakeImgBarrier(gcur_img, one, gcur_old, vk::ImageLayout::eGeneral, cs, wr),
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 5u, .pImageMemoryBarriers = b2.data()});

            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, temp_p);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, temp_pl, 0u, 1u, &temp_ds, 0u, nullptr);
            cmd.dispatch(hgx, hgy, 1u);

            const std::array<vk::ImageMemoryBarrier2, 4> b3{
                MakeImgBarrier(hcur_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(mcur_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(gcur_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd),
                MakeImgBarrier(ping_img, one, ping_old, vk::ImageLayout::eGeneral, cs, wr),
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 4u, .pImageMemoryBarriers = b3.data()});

            const RtGiAtrousPush p0{1, 0u, 0u, 0u};
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, at_p);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, at_pl, 0u, 1u, &at_ds, 0u, nullptr);
            cmd.pushConstants(at_pl, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(p0), &p0);
            cmd.dispatch(hgx, hgy, 1u);

            const vk::ImageMemoryBarrier2 b4 =
                MakeImgBarrier(ping_img, one, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, cs, rd);
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &b4});
        });

        scheduler_.Finish();
        if (!slot.stats_buf.is_coherent) {
            vmaInvalidateAllocation(alloc, slot.stats_buf.alloc, 0u, sizeof(RtGiGpuCounters));
        }
        RtGiGpuCounters cnt{};
        std::memcpy(&cnt, slot.stats_buf.mapped, sizeof(cnt));
        if (iter == 0u) {
            rep.traced_rays_med = cnt.traced_rays;
        } else if (iter == 1u) {
            rep.traced_rays_high = cnt.traced_rays;
        } else {
            rep.fused_gi_primary_rays = cnt.traced_rays;
            rep.fused_reused_hits = cnt.ao_occluded; // slot[4] = fused hits reused!
            if (!slot.rtao_stats_buf.is_coherent) {
                vmaInvalidateAllocation(alloc, slot.rtao_stats_buf.alloc, 0u, sizeof(RtRtaoGpuCounters));
            }
            RtRtaoGpuCounters rcnt{};
            std::memcpy(&rcnt, slot.rtao_stats_buf.mapped, sizeof(rcnt));
            rep.rtao_rays = rcnt.rtao_rays;
        }
    }

    // Read back denoised GI (`gi_ping_` B10G11R11F) AND full-res native `R8Unorm` RTAO (`t_ao_r8`)!
    OwnedBuffer rb_gi = CreateOwnedBuffer(u64(half_w_) * u64(half_h_) * 4ull,
                                          vk::BufferUsageFlagBits::eTransferDst, "RTGI:ReadbackGI",
                                          /*host_visible=*/true);
    OwnedBuffer rb_ao = CreateOwnedBuffer(u64(kW) * u64(kH),
                                          vk::BufferUsageFlagBits::eTransferDst, "RTAO:ReadbackR8",
                                          /*host_visible=*/true);
    scheduler_.Record([ping_img = gi_ping_.img.image, ao_img = t_ao_r8.img.image,
                       rb_gi_h = vk::Buffer{rb_gi.handle}, rb_ao_h = vk::Buffer{rb_ao.handle},
                       hw = half_w_, hh = half_h_](vk::CommandBuffer cmd) {
        const vk::ImageSubresourceRange one{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const std::array<vk::ImageMemoryBarrier2, 2> to_src{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = ping_img,
                .subresourceRange = one,
            },
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = ao_img,
                .subresourceRange = one,
            },
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2u, .pImageMemoryBarriers = to_src.data()});
        const vk::BufferImageCopy bic_gi{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .imageExtent = {hw, hh, 1u},
        };
        const vk::BufferImageCopy bic_ao{
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .imageExtent = {kW, kH, 1u},
        };
        cmd.copyImageToBuffer(ping_img, vk::ImageLayout::eTransferSrcOptimal, rb_gi_h, 1u, &bic_gi);
        cmd.copyImageToBuffer(ao_img, vk::ImageLayout::eTransferSrcOptimal, rb_ao_h, 1u, &bic_ao);
    });
    scheduler_.Finish();

    if (!rb_gi.is_coherent) {
        vmaInvalidateAllocation(alloc, rb_gi.alloc, 0u, rb_gi.size_bytes);
    }
    if (!rb_ao.is_coherent) {
        vmaInvalidateAllocation(alloc, rb_ao.alloc, 0u, rb_ao.size_bytes);
    }
    auto unpack_ufloat = [](u32 bits, u32 mant_bits) noexcept -> float {
        const u32 exp = bits >> mant_bits;
        const u32 mant = bits & ((1u << mant_bits) - 1u);
        if (exp == 0u) {
            return std::ldexp(float(mant), -14 - int(mant_bits));
        }
        if (exp == 31u) {
            return 0.0f;
        }
        return std::ldexp(float((1u << mant_bits) | mant), int(exp) - 15 - int(mant_bits));
    };
    const auto* raw32 = static_cast<const u32*>(rb_gi.mapped);
    float peak_l = 0.0f;
    for (u32 i = 0u; i < half_w_ * half_h_; ++i) {
        const u32 p = raw32[i];
        const float r = unpack_ufloat(p & 0x7FFu, 6u);
        const float g = unpack_ufloat((p >> 11u) & 0x7FFu, 6u);
        const float b = unpack_ufloat((p >> 22u) & 0x3FFu, 5u);
        peak_l = std::max(peak_l, 0.2126f * r + 0.7152f * g + 0.0722f * b);
    }
    const auto* raw8 = static_cast<const u8*>(rb_ao.mapped);
    float min_ao = 1.0f;
    float max_ao = 0.0f;
    for (u32 i = 0u; i < kW * kH; ++i) {
        const float a = float(raw8[i]) * (1.0f / 255.0f);
        min_ao = std::min(min_ao, a);
        max_ao = std::max(max_ao, a);
    }
    rep.peak_gi_luma = peak_l;
    rep.min_rtao = min_ao;
    rep.max_rtao = max_ao;
    rep.vram_while_active_bytes = total_vram_bytes_;

    DestroyOwnedBufferNow(rb_gi);
    DestroyOwnedBufferNow(rb_ao);
    DestroyOwnedBufferNow(st_depth);
    DestroyOwnedBufferNow(st_norm);
    DestroyOwnedBufferNow(st_g0);
    DestroyOwnedImageNow(t_hdr);
    DestroyOwnedImageNow(t_depth);
    DestroyOwnedImageNow(t_norm);
    DestroyOwnedImageNow(t_g0);
    DestroyOwnedImageNow(t_ao_r8);
    DestroyOwnedBufferNow(dir_buf);
    DestroyOwnedBufferNow(lights_buf);
    DestroyOwnedBufferNow(meta_buf);
    tlas_h.reset();
    blas_h.reset();
    DestroyOwnedBufferNow(scratch_buf);
    DestroyOwnedBufferNow(tlas_buf);
    DestroyOwnedBufferNow(inst_buf);
    DestroyOwnedBufferNow(blas_buf);
    DestroyOwnedBufferNow(ib);
    DestroyOwnedBufferNow(vb);

    // Regression guard: verify async On -> Off(wait_idle=false) -> On re-init (0 null UBO / 0 UAF)!
    ReleaseDisabledTargets(/*wait_idle=*/false);
    if (!EnsureInitialized() || !EnsureRtaoTargets(kW, kH) || !EnsureGiTargets(kW, kH) ||
        !ring_[0].trace_ubo.mapped || !ring_[0].rtao_trace_ubo.mapped || !ring_[0].rad_set0 ||
        !ring_[0].rtao_trace_set0) {
        rep.failure_reason = "Async ReleaseDisabledTargets(false) -> re-EnsureInitialized failed";
        ReleaseDisabledTargets(/*wait_idle=*/true);
        return rep;
    }

    ReleaseDisabledTargets(/*wait_idle=*/true);
    rep.vram_after_release_bytes = total_vram_bytes_;

    if (rep.traced_rays_med == 0u || rep.traced_rays_high == 0u) {
        rep.failure_reason = "Expected standalone GI traced_rays > 0 in both Medium and High";
    } else if (rep.traced_rays_high <= rep.traced_rays_med) {
        rep.failure_reason = "Expected High full half-res rays > Medium checkerboard rays";
    } else if (rep.rtao_rays == 0u) {
        rep.failure_reason = "Expected Hardware RTAO rays > 0";
    } else if (rep.fused_gi_primary_rays != 0u || rep.fused_reused_hits == 0u) {
        rep.failure_reason = "Expected fused RT-GI to reuse RTAO RG32Uint hits with 0 primary rays";
    } else if (rep.peak_gi_luma <= 0.05f) {
        rep.failure_reason = "Expected visible GI bounce luminance > 0.05";
    } else if (rep.min_rtao >= 0.70f || rep.max_rtao <= 0.85f) {
        rep.failure_reason = "Expected native R8Unorm RTAO crevice contrast (< 0.70 to > 0.85)";
    } else if (rep.vram_after_release_bytes != 0u) {
        rep.failure_reason = "Expected strictly 0 B VRAM after ReleaseDisabledTargets";
    } else {
        rep.passed = true;
    }
    return rep;
}

} // namespace Vulkan

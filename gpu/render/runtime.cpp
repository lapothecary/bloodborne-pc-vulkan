// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>

#include <boost/container/small_vector.hpp>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan_format_traits.hpp>

#include "bbgpu/shaders/csm_dyn_overlay_frag.h"
#include "bbgpu/shaders/csm_dyn_overlay_vert.h"
#include "bbgpu/shaders/csm_normal_shadow_frag.h"
#include "shader/runtime_info.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "render/gcn_to_vk.h"
#include "render/vk_gpu_profiler.h"
#include "textures/blitter.h"
#include "textures/direct_textures.h"
#include "upscale/vk_scene_resolution.h"
#include "vulkan/instance.h"
#include "render/scheduler.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

namespace Vulkan {

namespace {

using Stage = vk::PipelineStageFlagBits2;
using AccessBit = vk::AccessFlagBits2;
using Layout = vk::ImageLayout;

constexpr vk::AccessFlags2 ReadAccesses =
    AccessBit::eIndexRead | AccessBit::eVertexAttributeRead | AccessBit::eUniformRead |
    AccessBit::eShaderRead | AccessBit::eColorAttachmentRead |
    AccessBit::eDepthStencilAttachmentRead | AccessBit::eTransferRead | AccessBit::eMemoryRead;
constexpr vk::AccessFlags2 WriteAccesses =
    AccessBit::eShaderWrite | AccessBit::eColorAttachmentWrite |
    AccessBit::eDepthStencilAttachmentWrite | AccessBit::eTransferWrite | AccessBit::eMemoryWrite |
    AccessBit::eTransformFeedbackWriteEXT;

/// The Vulkan image type of a GCN one (1D, 2D or 3D).
vk::ImageType DimensionOf(Gcn::ImageType type) noexcept {
    switch (type) {
    case Gcn::ImageType::Color1D:
    case Gcn::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case Gcn::ImageType::Color2D:
    case Gcn::ImageType::Color2DMsaa:
    case Gcn::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case Gcn::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("image type {}", u32(type));
    }
}

/// Layer counts for a copy that Vulkan accepts: 3D images have one; same types copy the same
/// number; between 2D and 3D the 2D layers match the 3D depth.
std::pair<u32, u32> CopyLayers(const VideoCore::ImageInfo& src, const VideoCore::ImageInfo& dst,
                               u32 depth) {
    const auto src_type = DimensionOf(src.type);
    const auto dst_type = DimensionOf(dst.type);
    u32 src_layers = src_type == vk::ImageType::e3D ? 1 : src.resources.layers;
    u32 dst_layers = dst_type == vk::ImageType::e3D ? 1 : dst.resources.layers;
    if (src_type == dst_type) {
        src_layers = dst_layers = std::min(src_layers, dst_layers);
    } else if (src_type == vk::ImageType::e2D && dst_type == vk::ImageType::e3D) {
        src_layers = depth;
    } else if (src_type == vk::ImageType::e3D && dst_type == vk::ImageType::e2D) {
        dst_layers = depth;
    }
    return {src_layers, dst_layers};
}

/// The bytes of the buffer a buffer <-> image copy reaches (from its offset).
u32 BufferImageCopySize(const vk::BufferImageCopy& copy, vk::Format format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;
    const auto block = vk::blockExtent(format);
    const u32 block_size = vk::blockSize(format);
    const u32 row_pitch = (row_length / block[0]) * block_size;
    const u32 slice_pitch = (height / block[1]) * row_pitch;
    const u32 width_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u32 slices = copy.imageExtent.depth * copy.imageSubresource.layerCount;
    return (slices - 1) * slice_pitch + (height_blocks - 1) * row_pitch + width_blocks * block_size;
}

/// The written image now holds what the source holds (or new GPU data) and no stale upload.
void MarkCopied(VideoCore::Image* dst, VideoCore::ImageFlagBits modified) {
    if (bool(modified)) {
        dst->prompt_icon_checked = false;
    }
    dst->flags |= modified;
    if (VideoCore::True(modified & VideoCore::ImageFlagBits::GpuModified)) {
        dst->flags &= ~VideoCore::ImageFlagBits::CpuUploadedTex;
    }
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
    dst->InvalidateCopySource();
}

std::atomic<bool> g_csm_static_cache_low_vram{false};
std::atomic<u64> g_csm_dyn_draws_total{0ull};
std::atomic<u64> g_csm_dyn_overlays_total{0ull};
std::atomic<bool> g_local_shadow_static_low_vram{false};
std::atomic<u32> g_local_shadow_static_epoch{1u};
std::atomic<u64> g_ls_gpu_saves_ok{0u};
std::atomic<u64> g_ls_gpu_saves_fail{0u};
std::atomic<u64> g_ls_gpu_load_c_ok{0u};
std::atomic<u64> g_ls_gpu_load_c_fail{0u};
std::atomic<u64> g_ls_gpu_load_d_ok{0u};
std::atomic<u64> g_ls_gpu_load_d_skip{0u};
std::atomic<u64> g_ls_gpu_load_d_fail{0u};
std::atomic<u64> g_ls_gpu_save_full_ok{0u};
std::atomic<u64> g_ls_gpu_save_full_fail{0u};
std::atomic<u64> g_ls_gpu_load_full_ok{0u};
std::atomic<u64> g_ls_gpu_load_full_fail{0u};

} // namespace

void Runtime::NoteCsmDynamicDraw() noexcept {
    ++csm_dyn_atlas.draw_count;
    g_csm_dyn_draws_total.fetch_add(1ull, std::memory_order_relaxed);
}

void Runtime::NoteCsmDynamicOverlay() noexcept {
    g_csm_dyn_overlays_total.fetch_add(1ull, std::memory_order_relaxed);
}

u64 Runtime::CsmDynamicTotalDraws() noexcept {
    return g_csm_dyn_draws_total.load(std::memory_order_relaxed);
}

u64 Runtime::CsmDynamicTotalOverlays() noexcept {
    return g_csm_dyn_overlays_total.load(std::memory_order_relaxed);
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_},
      blitter{std::make_unique<VideoCore::ImageBlitter>(instance_, scheduler_)},
      staging_pool{instance_, scheduler_} {
    g_csm_static_cache_low_vram.store(instance_.IsLowVramDevice(), std::memory_order_relaxed);
    g_local_shadow_static_low_vram.store(instance_.IsLowVramDevice(), std::memory_order_relaxed);
    const char* csm_sc_env = std::getenv("BB_CSM_STATIC_CACHE");
    const bool csm_sc_on =
        !instance_.IsLowVramDevice() && !(csm_sc_env && csm_sc_env[0] == '0' && csm_sc_env[1] == '\0');
    csm_dyn_atlas.far_redirect_possible.store(csm_sc_on, std::memory_order_relaxed);
}

Runtime::~Runtime() {
    const vk::Device dev = instance.GetDevice();
    for (u32 i = 0; i < csm_dyn_atlas.overlay_pipe_count; ++i) {
        if (csm_dyn_atlas.overlay_pipes[i].pipeline) {
            dev.destroyPipeline(csm_dyn_atlas.overlay_pipes[i].pipeline);
        }
    }
    for (u32 i = 0; i < csm_dyn_atlas.normal_pipe_count; ++i) {
        if (csm_dyn_atlas.normal_pipes[i].pipeline) {
            dev.destroyPipeline(csm_dyn_atlas.normal_pipes[i].pipeline);
        }
    }
    if (csm_dyn_atlas.normal_fs) {
        dev.destroyShaderModule(csm_dyn_atlas.normal_fs);
    }
    if (csm_dyn_atlas.normal_layout) {
        dev.destroyPipelineLayout(csm_dyn_atlas.normal_layout);
    }
    if (csm_dyn_atlas.normal_dsl) {
        dev.destroyDescriptorSetLayout(csm_dyn_atlas.normal_dsl);
    }
    if (csm_dyn_atlas.overlay_vs) {
        dev.destroyShaderModule(csm_dyn_atlas.overlay_vs);
    }
    if (csm_dyn_atlas.overlay_fs) {
        dev.destroyShaderModule(csm_dyn_atlas.overlay_fs);
    }
    if (csm_dyn_atlas.view) {
        dev.destroyImageView(csm_dyn_atlas.view);
    }
    if (csm_dyn_atlas.image) {
        BbStats::vk_image_bytes.fetch_sub(csm_dyn_atlas.size_bytes, std::memory_order_relaxed);
        vmaDestroyImage(instance.GetAllocator(), csm_dyn_atlas.image, csm_dyn_atlas.allocation);
    }
    csm_dyn_atlas.image = vk::Image{};
    csm_dyn_atlas.view = vk::ImageView{};
    csm_dyn_atlas.allocation = nullptr;
    csm_dyn_atlas.size_bytes = 0;
    csm_dyn_atlas.overlay_vs = vk::ShaderModule{};
    csm_dyn_atlas.overlay_fs = vk::ShaderModule{};
    csm_dyn_atlas.overlay_pipe_count = 0;
    csm_dyn_atlas.normal_dsl = vk::DescriptorSetLayout{};
    csm_dyn_atlas.normal_layout = vk::PipelineLayout{};
    csm_dyn_atlas.normal_fs = vk::ShaderModule{};
    csm_dyn_atlas.normal_pipe_count = 0;
    csm_dyn_atlas.redirect_active.store(false, std::memory_order_relaxed);
    csm_dyn_atlas.far_redirect_possible.store(false, std::memory_order_relaxed);
    csm_dyn_atlas.sampled_ready = false;
    for (auto& slot : local_shadow_static_slots) {
        if (slot.color_image) {
            BbStats::vk_image_bytes.fetch_sub(slot.color_bytes, std::memory_order_relaxed);
            vmaDestroyImage(instance.GetAllocator(), slot.color_image, slot.color_alloc);
        }
        if (slot.depth_image) {
            BbStats::vk_image_bytes.fetch_sub(slot.depth_bytes, std::memory_order_relaxed);
            vmaDestroyImage(instance.GetAllocator(), slot.depth_image, slot.depth_alloc);
        }
        slot = {};
    }
    for (auto& slot : local_shadow_full_slots) {
        if (slot.color_image) {
            BbStats::vk_image_bytes.fetch_sub(slot.color_bytes, std::memory_order_relaxed);
            vmaDestroyImage(instance.GetAllocator(), slot.color_image, slot.color_alloc);
        }
        slot = {};
    }
}

bool Runtime::IsCsmStaticCacheLowVram() noexcept {
    return g_csm_static_cache_low_vram.load(std::memory_order_relaxed);
}

bool Runtime::IsLocalShadowStaticCacheLowVram() noexcept {
    return g_local_shadow_static_low_vram.load(std::memory_order_relaxed);
}

u32 Runtime::LocalShadowStaticEpoch() noexcept {
    return g_local_shadow_static_epoch.load(std::memory_order_acquire);
}

void Runtime::BumpLocalShadowStaticEpoch() noexcept {
    g_local_shadow_static_epoch.fetch_add(1u, std::memory_order_acq_rel);
}

Runtime::LocalShadowGpuStats Runtime::GetLocalShadowGpuStats() noexcept {
    return {
        .saves_ok = g_ls_gpu_saves_ok.load(std::memory_order_relaxed),
        .saves_fail = g_ls_gpu_saves_fail.load(std::memory_order_relaxed),
        .load_c_ok = g_ls_gpu_load_c_ok.load(std::memory_order_relaxed),
        .load_c_fail = g_ls_gpu_load_c_fail.load(std::memory_order_relaxed),
        .load_d_ok = g_ls_gpu_load_d_ok.load(std::memory_order_relaxed),
        .load_d_skip = g_ls_gpu_load_d_skip.load(std::memory_order_relaxed),
        .load_d_fail = g_ls_gpu_load_d_fail.load(std::memory_order_relaxed),
        .save_full_ok = g_ls_gpu_save_full_ok.load(std::memory_order_relaxed),
        .save_full_fail = g_ls_gpu_save_full_fail.load(std::memory_order_relaxed),
        .load_full_ok = g_ls_gpu_load_full_ok.load(std::memory_order_relaxed),
        .load_full_fail = g_ls_gpu_load_full_fail.load(std::memory_order_relaxed),
    };
}

void Runtime::NoteLocalShadowGpuFail(u32 kind) noexcept {
    if (kind == 0u) {
        g_ls_gpu_saves_fail.fetch_add(1u, std::memory_order_relaxed);
    } else if (kind == 1u) {
        g_ls_gpu_load_c_fail.fetch_add(1u, std::memory_order_relaxed);
    } else if (kind == 2u) {
        g_ls_gpu_load_d_fail.fetch_add(1u, std::memory_order_relaxed);
    } else if (kind == 3u) {
        g_ls_gpu_save_full_fail.fetch_add(1u, std::memory_order_relaxed);
    } else if (kind == 4u) {
        g_ls_gpu_load_full_fail.fetch_add(1u, std::memory_order_relaxed);
    } else if (kind == 5u) {
        g_ls_gpu_load_d_skip.fetch_add(1u, std::memory_order_relaxed);
    }
}

bool Runtime::LocalShadowStaticCacheAllowed() noexcept {
    static const bool env_enabled = []() {
        const char* v = std::getenv("BB_VSM_STATIC_CACHE");
        if (!v || !*v) {
            return true;
        }
        return std::atoi(v) != 0;
    }();
    return env_enabled && !g_local_shadow_static_low_vram.load(std::memory_order_relaxed) &&
           BbSettings::EffectiveDynamicShadowsMode() >= 1;
}

void Runtime::RetireLocalShadowStaticSlot(u32 slot_id) {
    if (slot_id >= kMaxLocalShadowStaticSlots) {
        return;
    }
    auto& slot = local_shadow_static_slots[slot_id];
    if (!slot.color_image && !slot.depth_image) {
        slot.valid = false;
        slot.cam_hash = 0ull;
        return;
    }
    const VmaAllocator allocator = instance.GetAllocator();
    const VkImage old_color = slot.color_image;
    const VmaAllocation old_color_alloc = slot.color_alloc;
    const vk::DeviceSize old_color_bytes = slot.color_bytes;
    const VkImage old_depth = slot.depth_image;
    const VmaAllocation old_depth_alloc = slot.depth_alloc;
    const vk::DeviceSize old_depth_bytes = slot.depth_bytes;
    slot = {};
    scheduler.DeferOperation(
        [allocator, old_color, old_color_alloc, old_color_bytes, old_depth, old_depth_alloc,
         old_depth_bytes]() {
            if (old_color) {
                BbStats::vk_image_bytes.fetch_sub(old_color_bytes, std::memory_order_relaxed);
                vmaDestroyImage(allocator, old_color, old_color_alloc);
            }
            if (old_depth) {
                BbStats::vk_image_bytes.fetch_sub(old_depth_bytes, std::memory_order_relaxed);
                vmaDestroyImage(allocator, old_depth, old_depth_alloc);
            }
        });
}

void Runtime::RetireLocalShadowFullSlot(u32 slot_id) {
    if (slot_id >= kMaxLocalShadowFullSlots) {
        return;
    }
    auto& slot = local_shadow_full_slots[slot_id];
    if (!slot.color_image) {
        slot.valid = false;
        slot.cam_hash = 0ull;
        return;
    }
    const VmaAllocator allocator = instance.GetAllocator();
    const VkImage old_color = slot.color_image;
    const VmaAllocation old_color_alloc = slot.color_alloc;
    const vk::DeviceSize old_color_bytes = slot.color_bytes;
    slot = {};
    scheduler.DeferOperation([allocator, old_color, old_color_alloc, old_color_bytes]() {
        if (old_color) {
            BbStats::vk_image_bytes.fetch_sub(old_color_bytes, std::memory_order_relaxed);
            vmaDestroyImage(allocator, old_color, old_color_alloc);
        }
    });
}

void Runtime::RetireAllLocalShadowStaticSlots() {
    for (u32 i = 0u; i < kMaxLocalShadowStaticSlots; ++i) {
        RetireLocalShadowStaticSlot(i);
    }
    for (u32 i = 0u; i < kMaxLocalShadowFullSlots; ++i) {
        RetireLocalShadowFullSlot(i);
    }
    BumpLocalShadowStaticEpoch();
}

bool Runtime::SaveLocalShadowStaticFace(u32 slot_id, u32 dim, u64 cam_hash,
                                        VideoCore::Image* live_color, u32 color_layer,
                                        VideoCore::Image* live_depth, u32 depth_layer) {
    if (slot_id >= kMaxLocalShadowStaticSlots ||
        (dim != 512u && dim != 256u && dim != 128u && dim != 64u) ||
        !live_color || !live_color->backing || !live_depth || !live_depth->backing ||
        instance.IsLowVramDevice() ||
        g_local_shadow_static_low_vram.load(std::memory_order_relaxed)) {
        g_ls_gpu_saves_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    const auto& color_ci = live_color->backing->image.image_ci;
    const auto& depth_ci = live_depth->backing->image.image_ci;
    const vk::ImageAspectFlags depth_aspect =
        live_depth->aspect_mask & vk::ImageAspectFlagBits::eDepth;
    if (!depth_aspect || color_ci.samples != vk::SampleCountFlagBits::e1 ||
        depth_ci.samples != vk::SampleCountFlagBits::e1 ||
        live_color->info.size.width != dim || live_color->info.size.height != dim ||
        live_depth->info.size.width != dim || live_depth->info.size.height != dim ||
        color_layer >= live_color->info.resources.layers ||
        depth_layer >= live_depth->info.resources.layers) {
        g_ls_gpu_saves_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    scheduler.EndRendering();
    FlushPendingClear(live_color);
    FlushPendingClear(live_depth);

    auto& slot = local_shadow_static_slots[slot_id];
    const bool need_recreate =
        !slot.color_image || !slot.depth_image || slot.dim != dim ||
        slot.color_format != color_ci.format || slot.depth_format != depth_ci.format;
    if (need_recreate) {
        RetireLocalShadowStaticSlot(slot_id);
        const auto create_backing = [&](vk::Format fmt, VkImage& out_img, VmaAllocation& out_alloc,
                                        vk::DeviceSize& out_bytes) -> bool {
            const vk::ImageCreateInfo ci{
                .imageType = vk::ImageType::e2D,
                .format = fmt,
                .extent = {dim, dim, 1u},
                .mipLevels = 1u,
                .arrayLayers = 1u,
                .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eTransferSrc |
                         vk::ImageUsageFlagBits::eTransferDst,
                .sharingMode = vk::SharingMode::eExclusive,
                .initialLayout = vk::ImageLayout::eUndefined,
            };
            const VkImageCreateInfo vk_ci = ci;
            const VmaAllocationCreateInfo alloc_ci{
                .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                .priority = 0.65f,
            };
            VmaAllocationInfo info{};
            const VkResult res =
                vmaCreateImage(instance.GetAllocator(), &vk_ci, &alloc_ci, &out_img, &out_alloc, &info);
            if (res != VK_SUCCESS || !out_img) {
                return false;
            }
            out_bytes = info.size;
            BbStats::vk_image_bytes.fetch_add(info.size, std::memory_order_relaxed);
            return true;
        };
        VkImage c_img{};
        VmaAllocation c_alloc{};
        vk::DeviceSize c_bytes = 0;
        VkImage d_img{};
        VmaAllocation d_alloc{};
        vk::DeviceSize d_bytes = 0;
        if (!create_backing(color_ci.format, c_img, c_alloc, c_bytes) ||
            !create_backing(depth_ci.format, d_img, d_alloc, d_bytes)) {
            if (c_img) {
                BbStats::vk_image_bytes.fetch_sub(c_bytes, std::memory_order_relaxed);
                vmaDestroyImage(instance.GetAllocator(), c_img, c_alloc);
            }
            if (d_img) {
                BbStats::vk_image_bytes.fetch_sub(d_bytes, std::memory_order_relaxed);
                vmaDestroyImage(instance.GetAllocator(), d_img, d_alloc);
            }
            g_local_shadow_static_low_vram.store(true, std::memory_order_relaxed);
            RetireAllLocalShadowStaticSlots();
            return false;
        }
        slot.color_image = c_img;
        slot.color_alloc = c_alloc;
        slot.color_bytes = c_bytes;
        slot.color_format = color_ci.format;
        slot.color_layout = Layout::eUndefined;
        slot.depth_image = d_img;
        slot.depth_alloc = d_alloc;
        slot.depth_bytes = d_bytes;
        slot.depth_format = depth_ci.format;
        slot.depth_layout = Layout::eUndefined;
        slot.dim = dim;
    }

    const VideoCore::SubresourceRange c_range{
        .base = {.level = 0u, .layer = color_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    const VideoCore::SubresourceRange d_range{
        .base = {.level = 0u, .layer = depth_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    bool need_flush =
        Transit(live_color, Layout::eTransferSrcOptimal, Stage::eCopy, AccessBit::eTransferRead,
                c_range);
    need_flush |=
        Transit(live_depth, Layout::eTransferSrcOptimal, Stage::eCopy, AccessBit::eTransferRead,
                d_range);
    if (need_flush || !image_barriers.empty()) {
        FlushBarriers();
    }

    const vk::Image src_c = live_color->GetImage();
    const vk::Image src_d = live_depth->GetImage();
    const vk::Image dst_c = slot.color_image;
    const vk::Image dst_d = slot.depth_image;
    const Layout old_c_layout = slot.color_layout;
    const Layout old_d_layout = slot.depth_layout;
    slot.color_layout = Layout::eTransferDstOptimal;
    slot.depth_layout = Layout::eTransferDstOptimal;
    slot.cam_hash = cam_hash;
    slot.valid = true;

    scheduler.Record([src_c, src_d, dst_c, dst_d, old_c_layout, old_d_layout, color_layer,
                      depth_layer, depth_aspect, dim](vk::CommandBuffer cmdbuf) {
        const std::array<vk::ImageMemoryBarrier2, 2> pre_barriers{
            vk::ImageMemoryBarrier2{
                .srcStageMask = (old_c_layout == Layout::eUndefined) ? Stage::eNone : Stage::eCopy,
                .srcAccessMask = (old_c_layout == Layout::eUndefined)
                                     ? AccessBit::eNone
                                     : (AccessBit::eTransferRead | AccessBit::eTransferWrite),
                .dstStageMask = Stage::eCopy,
                .dstAccessMask = AccessBit::eTransferWrite,
                .oldLayout = old_c_layout,
                .newLayout = Layout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_c,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            },
            vk::ImageMemoryBarrier2{
                .srcStageMask = (old_d_layout == Layout::eUndefined) ? Stage::eNone : Stage::eCopy,
                .srcAccessMask = (old_d_layout == Layout::eUndefined)
                                     ? AccessBit::eNone
                                     : (AccessBit::eTransferRead | AccessBit::eTransferWrite),
                .dstStageMask = Stage::eCopy,
                .dstAccessMask = AccessBit::eTransferWrite,
                .oldLayout = old_d_layout,
                .newLayout = Layout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_d,
                .subresourceRange = {depth_aspect, 0u, 1u, 0u, 1u},
            },
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 2u,
            .pImageMemoryBarriers = pre_barriers.data(),
        });
        const vk::ImageCopy c_copy{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, color_layer, 1u},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .extent = {dim, dim, 1u},
        };
        const vk::ImageCopy d_copy{
            .srcSubresource = {depth_aspect, 0u, depth_layer, 1u},
            .dstSubresource = {depth_aspect, 0u, 0u, 1u},
            .extent = {dim, dim, 1u},
        };
        cmdbuf.copyImage(src_c, Layout::eTransferSrcOptimal, dst_c, Layout::eTransferDstOptimal,
                         c_copy);
        cmdbuf.copyImage(src_d, Layout::eTransferSrcOptimal, dst_d, Layout::eTransferDstOptimal,
                         d_copy);
    });
    g_ls_gpu_saves_ok.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool Runtime::LoadLocalShadowStaticColor(u32 slot_id, u32 dim, u64 cam_hash,
                                         VideoCore::Image* live_color, u32 color_layer) {
    if (slot_id >= kMaxLocalShadowStaticSlots || !live_color || !live_color->backing) {
        g_ls_gpu_load_c_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    auto& slot = local_shadow_static_slots[slot_id];
    if (!slot.valid || !slot.color_image || slot.dim != dim || slot.cam_hash != cam_hash ||
        slot.color_format != live_color->backing->image.image_ci.format ||
        live_color->info.size.width != dim || live_color->info.size.height != dim ||
        color_layer >= live_color->info.resources.layers) {
        g_ls_gpu_load_c_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    scheduler.EndRendering();
    // Discard any stale pending lazy clear on this exact slice; flush if targeting another slice.
    auto& pc = live_color->backing->pending_clear;
    if (pc.kind != VideoCore::Image::BackingImage::PendingClear::Kind::None) {
        if (pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
            pc.base_level == 0u && pc.base_layer == color_layer && pc.level_count == 1u &&
            pc.layer_count == 1u) {
            pc = {};
        } else {
            FlushPendingClear(live_color);
        }
    }

    const VideoCore::SubresourceRange c_range{
        .base = {.level = 0u, .layer = color_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    if (Transit(live_color, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite,
                c_range) ||
        !image_barriers.empty()) {
        FlushBarriers();
    }

    const vk::Image src_c = slot.color_image;
    const vk::Image dst_c = live_color->GetImage();
    const Layout old_c_layout = slot.color_layout;
    slot.color_layout = Layout::eTransferSrcOptimal;

    scheduler.Record([src_c, dst_c, old_c_layout, color_layer, dim](vk::CommandBuffer cmdbuf) {
        if (old_c_layout != Layout::eTransferSrcOptimal) {
            const vk::ImageMemoryBarrier2 pre{
                .srcStageMask = Stage::eCopy,
                .srcAccessMask = AccessBit::eTransferWrite,
                .dstStageMask = Stage::eCopy,
                .dstAccessMask = AccessBit::eTransferRead,
                .oldLayout = old_c_layout,
                .newLayout = Layout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_c,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &pre,
            });
        }
        const vk::ImageCopy c_copy{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0u, color_layer, 1u},
            .extent = {dim, dim, 1u},
        };
        cmdbuf.copyImage(src_c, Layout::eTransferSrcOptimal, dst_c, Layout::eTransferDstOptimal,
                         c_copy);
    });
    MarkCopied(live_color, VideoCore::ImageFlagBits::GpuModified);
    g_ls_gpu_load_c_ok.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool Runtime::LoadLocalShadowStaticDepth(u32 slot_id, u32 dim, u64 cam_hash,
                                         VideoCore::Image* live_depth, u32 depth_layer,
                                         bool has_dyn) {
    if (slot_id >= kMaxLocalShadowStaticSlots || !live_depth || !live_depth->backing) {
        g_ls_gpu_load_d_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    auto& slot = local_shadow_static_slots[slot_id];
    const vk::ImageAspectFlags depth_aspect =
        live_depth->aspect_mask & vk::ImageAspectFlagBits::eDepth;
    if (!slot.valid || !slot.depth_image || !depth_aspect || slot.dim != dim ||
        slot.cam_hash != cam_hash ||
        slot.depth_format != live_depth->backing->image.image_ci.format ||
        live_depth->info.size.width != dim || live_depth->info.size.height != dim ||
        depth_layer >= live_depth->info.resources.layers) {
        g_ls_gpu_load_d_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    // 0 dynamic draws on this Warm HIT face: skip both ClearDepth AND depth copy completely!
    if (!has_dyn) {
        g_ls_gpu_load_d_skip.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    scheduler.EndRendering();
    auto& pc = live_depth->backing->pending_clear;
    if (pc.kind != VideoCore::Image::BackingImage::PendingClear::Kind::None) {
        if (pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::DepthStencil &&
            pc.base_level == 0u && pc.base_layer == depth_layer && pc.level_count == 1u &&
            pc.layer_count == 1u) {
            pc = {};
        } else {
            FlushPendingClear(live_depth);
        }
    }

    const VideoCore::SubresourceRange d_range{
        .base = {.level = 0u, .layer = depth_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    if (Transit(live_depth, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite,
                d_range) ||
        !image_barriers.empty()) {
        FlushBarriers();
    }

    const vk::Image src_d = slot.depth_image;
    const vk::Image dst_d = live_depth->GetImage();
    const Layout old_d_layout = slot.depth_layout;
    slot.depth_layout = Layout::eTransferSrcOptimal;

    scheduler.Record([src_d, dst_d, old_d_layout, depth_layer, depth_aspect,
                      dim](vk::CommandBuffer cmdbuf) {
        if (old_d_layout != Layout::eTransferSrcOptimal) {
            const vk::ImageMemoryBarrier2 pre{
                .srcStageMask = Stage::eCopy,
                .srcAccessMask = AccessBit::eTransferWrite,
                .dstStageMask = Stage::eCopy,
                .dstAccessMask = AccessBit::eTransferRead,
                .oldLayout = old_d_layout,
                .newLayout = Layout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_d,
                .subresourceRange = {depth_aspect, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &pre,
            });
        }
        const vk::ImageCopy d_copy{
            .srcSubresource = {depth_aspect, 0u, 0u, 1u},
            .dstSubresource = {depth_aspect, 0u, depth_layer, 1u},
            .extent = {dim, dim, 1u},
        };
        cmdbuf.copyImage(src_d, Layout::eTransferSrcOptimal, dst_d, Layout::eTransferDstOptimal,
                         d_copy);
    });
    MarkCopied(live_depth, VideoCore::ImageFlagBits::GpuModified);
    g_ls_gpu_load_d_ok.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool Runtime::SaveLocalShadowFullFace(u32 slot_id, u32 dim, u64 cam_hash,
                                      VideoCore::Image* live_color, u32 color_layer) {
    if (slot_id >= kMaxLocalShadowFullSlots ||
        (dim != 512u && dim != 256u && dim != 128u && dim != 64u) || !live_color ||
        !live_color->backing || instance.IsLowVramDevice() ||
        g_local_shadow_static_low_vram.load(std::memory_order_relaxed)) {
        g_ls_gpu_save_full_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    const auto& color_ci = live_color->backing->image.image_ci;
    if (color_ci.samples != vk::SampleCountFlagBits::e1 || live_color->info.size.width != dim ||
        live_color->info.size.height != dim || color_layer >= live_color->info.resources.layers) {
        g_ls_gpu_save_full_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    scheduler.EndRendering();
    FlushPendingClear(live_color);

    auto& slot = local_shadow_full_slots[slot_id];
    const bool need_recreate =
        !slot.color_image || slot.dim != dim || slot.color_format != color_ci.format;
    if (need_recreate) {
        RetireLocalShadowFullSlot(slot_id);
        const vk::ImageCreateInfo ci{
            .imageType = vk::ImageType::e2D,
            .format = color_ci.format,
            .extent = {dim, dim, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        const VkImageCreateInfo vk_ci = ci;
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .priority = 0.60f,
        };
        VkImage c_img{};
        VmaAllocation c_alloc{};
        VmaAllocationInfo info{};
        const VkResult res =
            vmaCreateImage(instance.GetAllocator(), &vk_ci, &alloc_ci, &c_img, &c_alloc, &info);
        if (res != VK_SUCCESS || !c_img) {
            g_ls_gpu_save_full_fail.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        BbStats::vk_image_bytes.fetch_add(info.size, std::memory_order_relaxed);
        slot.color_image = c_img;
        slot.color_alloc = c_alloc;
        slot.color_bytes = info.size;
        slot.color_format = color_ci.format;
        slot.color_layout = Layout::eUndefined;
        slot.dim = dim;
    }

    const VideoCore::SubresourceRange c_range{
        .base = {.level = 0u, .layer = color_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    if (Transit(live_color, Layout::eTransferSrcOptimal, Stage::eCopy, AccessBit::eTransferRead,
                c_range) ||
        !image_barriers.empty()) {
        FlushBarriers();
    }

    const vk::Image src_c = live_color->GetImage();
    const vk::Image dst_c = slot.color_image;
    const Layout old_c_layout = slot.color_layout;
    slot.color_layout = Layout::eTransferDstOptimal;
    slot.cam_hash = cam_hash;
    slot.valid = true;

    scheduler.Record([src_c, dst_c, old_c_layout, color_layer, dim](vk::CommandBuffer cmdbuf) {
        const vk::ImageMemoryBarrier2 pre{
            .srcStageMask = (old_c_layout == Layout::eUndefined) ? Stage::eNone : Stage::eCopy,
            .srcAccessMask = (old_c_layout == Layout::eUndefined)
                                 ? AccessBit::eNone
                                 : (AccessBit::eTransferRead | AccessBit::eTransferWrite),
            .dstStageMask = Stage::eCopy,
            .dstAccessMask = AccessBit::eTransferWrite,
            .oldLayout = old_c_layout,
            .newLayout = Layout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst_c,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &pre,
        });
        const vk::ImageCopy c_copy{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, color_layer, 1u},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .extent = {dim, dim, 1u},
        };
        cmdbuf.copyImage(src_c, Layout::eTransferSrcOptimal, dst_c, Layout::eTransferDstOptimal,
                         c_copy);
    });
    g_ls_gpu_save_full_ok.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool Runtime::LoadLocalShadowFullColor(u32 slot_id, u32 dim, u64 cam_hash,
                                       VideoCore::Image* live_color, u32 color_layer) {
    if (slot_id >= kMaxLocalShadowFullSlots || !live_color || !live_color->backing) {
        g_ls_gpu_load_full_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    auto& slot = local_shadow_full_slots[slot_id];
    if (!slot.valid || !slot.color_image || slot.dim != dim || slot.cam_hash != cam_hash ||
        slot.color_format != live_color->backing->image.image_ci.format ||
        live_color->info.size.width != dim || live_color->info.size.height != dim ||
        color_layer >= live_color->info.resources.layers) {
        g_ls_gpu_load_full_fail.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }
    scheduler.EndRendering();
    auto& pc = live_color->backing->pending_clear;
    if (pc.kind != VideoCore::Image::BackingImage::PendingClear::Kind::None) {
        if (pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
            pc.base_level == 0u && pc.base_layer == color_layer && pc.level_count == 1u &&
            pc.layer_count == 1u) {
            pc = {};
        } else {
            FlushPendingClear(live_color);
        }
    }

    const VideoCore::SubresourceRange c_range{
        .base = {.level = 0u, .layer = color_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    if (Transit(live_color, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite,
                c_range) ||
        !image_barriers.empty()) {
        FlushBarriers();
    }

    const vk::Image src_c = slot.color_image;
    const vk::Image dst_c = live_color->GetImage();
    const Layout old_c_layout = slot.color_layout;
    slot.color_layout = Layout::eTransferSrcOptimal;

    scheduler.Record([src_c, dst_c, old_c_layout, color_layer, dim](vk::CommandBuffer cmdbuf) {
        if (old_c_layout != Layout::eTransferSrcOptimal) {
            const vk::ImageMemoryBarrier2 pre{
                .srcStageMask = Stage::eCopy,
                .srcAccessMask = AccessBit::eTransferWrite,
                .dstStageMask = Stage::eCopy,
                .dstAccessMask = AccessBit::eTransferRead,
                .oldLayout = old_c_layout,
                .newLayout = Layout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_c,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &pre,
            });
        }
        const vk::ImageCopy c_copy{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0u, color_layer, 1u},
            .extent = {dim, dim, 1u},
        };
        cmdbuf.copyImage(src_c, Layout::eTransferSrcOptimal, dst_c, Layout::eTransferDstOptimal,
                         c_copy);
    });
    MarkCopied(live_color, VideoCore::ImageFlagBits::GpuModified);
    g_ls_gpu_load_full_ok.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

void Runtime::RetireCsmDynamicAtlas() {
    if (!csm_dyn_atlas.image && !csm_dyn_atlas.view) {
        return;
    }
    const vk::Device dev = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();
    const vk::ImageView old_view = csm_dyn_atlas.view;
    const VkImage old_img = csm_dyn_atlas.image;
    const VmaAllocation old_alloc = csm_dyn_atlas.allocation;
    const vk::DeviceSize old_bytes = csm_dyn_atlas.size_bytes;
    csm_dyn_atlas.image = vk::Image{};
    csm_dyn_atlas.view = vk::ImageView{};
    csm_dyn_atlas.allocation = nullptr;
    csm_dyn_atlas.size_bytes = 0;
    csm_dyn_atlas.format = vk::Format::eUndefined;
    csm_dyn_atlas.width = 0;
    csm_dyn_atlas.height = 0;
    csm_dyn_atlas.layout = Layout::eUndefined;
    csm_dyn_atlas.redirect_active.store(false, std::memory_order_release);
    csm_dyn_atlas.sampled_ready = false;
    scheduler.DeferOperation([dev, allocator, old_view, old_img, old_alloc, old_bytes]() {
        if (old_view) {
            dev.destroyImageView(old_view);
        }
        if (old_img) {
            BbStats::vk_image_bytes.fetch_sub(old_bytes, std::memory_order_relaxed);
            vmaDestroyImage(allocator, old_img, old_alloc);
        }
    });
}

void Runtime::TickFrame() {
    staging_pool.TickFrame();
    if (!LocalShadowStaticCacheAllowed()) {
        bool any_alloc = false;
        for (const auto& s : local_shadow_static_slots) {
            if (s.color_image || s.depth_image) {
                any_alloc = true;
                break;
            }
        }
        if (!any_alloc) {
            for (const auto& s : local_shadow_full_slots) {
                if (s.color_image) {
                    any_alloc = true;
                    break;
                }
            }
        }
        if (any_alloc) {
            RetireAllLocalShadowStaticSlots();
        }
    }
}

bool Runtime::IsBufferAccessed(const VideoCore::Buffer* buffer, u64 offset, u64 size,
                               bool check_read) {
    if (!check_read && !pending_writes && !global_write) {
        return false;
    }
    if (global_write) {
        pending_buffer_hazard = true;
        return true; // a paged write may have touched it (AccessGlobal)
    }
    const u64 id = reinterpret_cast<u64>(buffer);
    const u64 last = offset + size - 1;
    const bool write_hazard = accesses.Overlaps(id, offset, last, AccessTracker::Kind::Write);
    const bool read_hazard =
        check_read && accesses.Overlaps(id, offset, last, AccessTracker::Kind::Read);
    if (read_hazard) {
        pending_war_hazard = true;
    }
    const bool accessed = write_hazard || read_hazard;
    if (accessed) {
        pending_buffer_hazard = true;
    }
    return accessed;
}

bool Runtime::IsGlobalAccessed(bool check_read) {
    const bool read_hazard = check_read && bool(pending_stages);
    if (read_hazard) {
        pending_war_hazard = true;
    }
    const bool accessed = global_write || bool(pending_writes) || read_hazard;
    if (accessed) {
        pending_buffer_hazard = true;
    }
    return accessed;
}

void Runtime::AccessBuffer(const VideoCore::Buffer* buffer, u64 offset, u64 size,
                           vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
    const u64 id = reinterpret_cast<u64>(buffer);
    u64 first = offset;
    u64 last = offset + size - 1;
    if (access & WriteAccesses) {
        accesses.Insert(id, first, last, AccessTracker::Kind::Write);
        pending_write_stages |= stage;
        pending_writes |= access & WriteAccesses;
    }
    if (access & ReadAccesses) {
        static const bool exact_reads =
            gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_StageBFastBind);
        if (!exact_reads && !BbToggle::Disabled(BbToggle::CoarseReadTracking)) {
            first &= ~u64{0xFFF};
            last |= 0xFFF;
        }
        accesses.Insert(id, first, last, AccessTracker::Kind::Read);
    }
    pending_stages |= stage;
}

void Runtime::AccessGlobal(vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
    pending_stages |= stage;
    if (access & AccessBit::eShaderWrite) {
        pending_write_stages |= stage;
        pending_writes |= AccessBit::eShaderWrite;
        global_write = true;
    }
}

void Runtime::FlushBarriers(bool include_graphics) {
    BeforeImageAccess();
    static const bool scoped_barriers =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_GpuBarrierCoalesce);
    static constexpr vk::PipelineStageFlags2 AllBufferStages =
        Stage::eDrawIndirect | Stage::eIndexInput | Stage::eVertexAttributeInput |
        Stage::eVertexShader | Stage::eTessellationControlShader |
        Stage::eTessellationEvaluationShader | Stage::eGeometryShader |
        Stage::eFragmentShader | Stage::eComputeShader | Stage::eCopy | Stage::eClear;
    static constexpr vk::AccessFlags2 AllBufferReadWriteAccesses =
        AccessBit::eIndirectCommandRead | AccessBit::eIndexRead |
        AccessBit::eVertexAttributeRead | AccessBit::eUniformRead |
        AccessBit::eShaderRead | AccessBit::eShaderWrite |
        AccessBit::eTransferRead | AccessBit::eTransferWrite;
    static constexpr vk::PipelineStageFlags2 ComputeTransferStages =
        Stage::eDrawIndirect | Stage::eComputeShader | Stage::eCopy | Stage::eClear;
    static constexpr vk::AccessFlags2 ComputeTransferAccesses =
        AccessBit::eIndirectCommandRead | AccessBit::eUniformRead |
        AccessBit::eShaderRead | AccessBit::eShaderWrite |
        AccessBit::eTransferRead | AccessBit::eTransferWrite;

    const bool has_gfx_war = pending_war_hazard &&
                             bool(pending_stages & ~ComputeTransferStages);
    const bool compute_transfer_only =
        !include_graphics && scoped_barriers && image_barriers.empty() && !global_write &&
        !has_gfx_war;

    auto src_stages =
        pending_write_stages | (pending_war_hazard ? pending_stages : vk::PipelineStageFlags2{});
    auto effective_writes = pending_writes;
    if (!compute_transfer_only) {
        src_stages |= deferred_gfx_src_stages;
        effective_writes |= deferred_gfx_writes;
    }
    const bool has_writes = bool(effective_writes);
    const bool memory = has_writes || (pending_buffer_hazard && bool(src_stages));
    if (!memory && image_barriers.empty()) {
        return;
    }
    const bool use_scoped_buffer_barrier = scoped_barriers && !global_write;
    const vk::PipelineStageFlags2 dst_stages =
        compute_transfer_only
            ? ComputeTransferStages
            : (use_scoped_buffer_barrier
                   ? AllBufferStages
                   : (Stage::eAllGraphics | Stage::eComputeShader | Stage::eTransfer));
    const vk::AccessFlags2 dst_access =
        !has_writes ? AccessBit::eNone
                    : (compute_transfer_only
                           ? ComputeTransferAccesses
                           : (use_scoped_buffer_barrier
                                  ? AllBufferReadWriteAccesses
                                  : (AccessBit::eMemoryRead | AccessBit::eMemoryWrite)));
    if (scheduler.IsRendering() || !image_barriers.empty()) {
        scheduler.EndRendering();
    }
    scheduler.Record([barrier = vk::MemoryBarrier2{
                          .srcStageMask = src_stages,
                          .srcAccessMask = effective_writes,
                          .dstStageMask = dst_stages,
                          .dstAccessMask = dst_access,
                      },
                      memory,
                      images = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>(
                          image_barriers.data(), image_barriers.size()))](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier2({
            .memoryBarrierCount = memory ? 1u : 0u,
            .pMemoryBarriers = &barrier,
            .imageMemoryBarrierCount = u32(images.size()),
            .pImageMemoryBarriers = images.data(),
        });
    });
    image_barriers.clear();
    if (memory) {
        if (compute_transfer_only) {
            if (bool(pending_writes)) {
                deferred_gfx_src_stages |= pending_write_stages;
                deferred_gfx_writes |= pending_writes;
            }
        } else {
            deferred_gfx_src_stages = {};
            deferred_gfx_writes = {};
        }
        if (pending_war_hazard) {
            pending_stages = {};
            accesses.Clear();
        } else {
            pending_stages &= ~src_stages;
            accesses.ClearWrites();
        }
        pending_write_stages = {};
        pending_writes = {};
        pending_buffer_hazard = false;
        pending_war_hazard = false;
        global_write = false;
    }
}

void Runtime::FlushImageBarriers() {
    if (image_barriers.empty()) {
        return;
    }
    scheduler.EndRendering();
    scheduler.Record([images = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>(
                          image_barriers.data(), image_barriers.size()))](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(images.size()),
            .pImageMemoryBarriers = images.data(),
        });
    });
    image_barriers.clear();
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> range,
                      std::source_location caller) {
    BeforeImageAccess();
    if (image && image->backing && image->backing->HasPendingClear()) [[unlikely]] {
        FlushPendingClear(image);
    }
    if (async_acquire_hook) [[unlikely]] {
        async_acquire_hook(async_acquire_context, image);
    }
    if (scene_targets) {
        scene_targets->NativeAccess(*image, dst_access, caller);
    }
    constexpr vk::AccessFlags2 kWriteAccessMask =
        vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderStorageWrite |
        vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eHostWrite |
        vk::AccessFlagBits2::eMemoryWrite;
    if (bool(dst_access & kWriteAccessMask)) {
        image->InvalidateCopySource();
    }
    // Never batch two overlapping transitions for the same VkImage into a single
    // vkCmdPipelineBarrier2 call: Vulkan executes barriers within one command concurrently,
    // which turns back-to-back layout transitions into a SyncVal WRITE_AFTER_WRITE hazard.
    bool flushed = false;
    if (!image_barriers.empty()) {
        const vk::Image handle = image->GetImage();
        const u32 req_mip_lo =
            range ? (range->base.level >= image->host_mip_offset
                         ? range->base.level - image->host_mip_offset
                         : 0u)
                  : 0u;
        const u32 req_mip_hi =
            range ? ((range->base.level + range->extent.levels > image->host_mip_offset)
                         ? (range->base.level + range->extent.levels - image->host_mip_offset)
                         : 0u)
                  : ~0u;
        const u32 req_lay_lo = range ? range->base.layer : 0u;
        const u32 req_lay_hi = range ? (range->base.layer + range->extent.layers) : ~0u;
        for (const auto& pending : image_barriers) {
            if (pending.image != handle) {
                continue;
            }
            const auto& sr = pending.subresourceRange;
            const u32 p_mip_lo = sr.baseMipLevel;
            const u32 p_mip_hi = (sr.levelCount == VK_REMAINING_MIP_LEVELS)
                                     ? ~0u
                                     : (sr.baseMipLevel + sr.levelCount);
            const u32 p_lay_lo = sr.baseArrayLayer;
            const u32 p_lay_hi = (sr.layerCount == VK_REMAINING_ARRAY_LAYERS)
                                     ? ~0u
                                     : (sr.baseArrayLayer + sr.layerCount);
            if (p_mip_lo < req_mip_hi && req_mip_lo < p_mip_hi && p_lay_lo < req_lay_hi &&
                req_lay_lo < p_lay_hi) [[unlikely]] {
                FlushImageBarriers();
                flushed = true;
                break;
            }
        }
    }
    const size_t before = image_barriers.size();
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, range);
    return flushed || image_barriers.size() != before;
}

Runtime::TransferMark::TransferMark(Runtime& runtime, const char* what,
                                    const VideoCore::Image& image) {
    profiler = GpuProfiler::Get();
    if (!profiler || !profiler->Records(&runtime.scheduler)) {
        profiler = nullptr;
        return;
    }
    resume = profiler->Current();
    const auto& info = image.info;
    const u64 key = (u64(reinterpret_cast<uintptr_t>(what)) << 20) ^
                    (u64(info.pixel_format) << 40) ^ (u64(info.size.width) << 16) ^
                    info.size.height ^ 0x7A5Full;
    profiler->Mark(key, [&] {
        return fmt::format("{} {} {}x{}", what, vk::to_string(info.pixel_format),
                           info.size.width, info.size.height);
    });
}

Runtime::TransferMark::~TransferMark() {
    if (profiler && resume) {
        profiler->Resume(resume);
    }
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies) {
    scheduler.EndRendering();
    // Many regions (HLE copy shaders) are tracked as one bounding range per buffer:
    // conservative for barriers, and two lookups instead of two per region.
    static const size_t bounded_threshold =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_GpuBarrierCoalesce) ? 8 : 64;
    const bool bounded = copies.size() > bounded_threshold;
    u64 src_min = ~0ULL, src_max = 0, dst_min = ~0ULL, dst_max = 0;
    bool needs_flush = false;
    for (const auto& copy : copies) {
        if (bounded) {
            src_min = std::min<u64>(src_min, copy.srcOffset);
            src_max = std::max<u64>(src_max, copy.srcOffset + copy.size);
            dst_min = std::min<u64>(dst_min, copy.dstOffset);
            dst_max = std::max<u64>(dst_max, copy.dstOffset + copy.size);
        } else {
            needs_flush = needs_flush || IsBufferAccessed(src, copy.srcOffset, copy.size) ||
                          IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
        }
    }
    if (bounded) {
        needs_flush = IsBufferAccessed(src, src_min, src_max - src_min) ||
                      IsBufferAccessed(dst, dst_min, dst_max - dst_min, true);
    }
    if (needs_flush) {
        FlushBarriers(false);
    }
    // BB_GPU_PROFILE: buffer copies get a mark of their own (by size class), as image transfers.
    GpuProfiler* profiler = GpuProfiler::Get();
    u64 resume = 0;
    if (profiler && profiler->Records(&scheduler)) {
        u64 total = 0;
        for (const auto& copy : copies) {
            total += copy.size;
        }
        const u32 log2 = total ? u32(std::bit_width(total) - 1) : 0;
        resume = profiler->Current();
        profiler->Mark(0xB0FC'0000ull + log2, [log2] {
            return fmt::format("buffer copy, {} KiB class", (1ull << log2) >> 10);
        });
    }
    scheduler.Record([src = src->Handle(), dst = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src, dst, u32(regions.size()), regions.data());
    });
    if (resume) {
        profiler->Resume(resume);
    }
    if (bounded) {
        AccessBuffer(src, src_min, src_max - src_min, Stage::eCopy, AccessBit::eTransferRead);
        AccessBuffer(dst, dst_min, dst_max - dst_min, Stage::eCopy, AccessBit::eTransferWrite);
        return;
    }
    for (const auto& copy : copies) {
        AccessBuffer(src, copy.srcOffset, copy.size, Stage::eCopy, AccessBit::eTransferRead);
        AccessBuffer(dst, copy.dstOffset, copy.size, Stage::eCopy, AccessBit::eTransferWrite);
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    scheduler.EndRendering();
    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers(false);
    }
    scheduler.Record([dst = dst->Handle(), offset, size, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(dst, offset, size, value);
    });
    AccessBuffer(dst, offset, size, Stage::eClear, AccessBit::eTransferWrite);
}

void Runtime::CopyFromGuestChunk(vk::Buffer src, const VideoCore::Buffer* dst,
                                 std::span<const vk::BufferCopy> copies) {
    if (copies.empty()) {
        return;
    }
    scheduler.EndRendering();
    const bool needs_flush = std::ranges::any_of(copies, [&](const vk::BufferCopy& copy) {
        return IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
    });
    if (needs_flush) {
        FlushBarriers(false);
    }
    scheduler.Record([src, dst = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src, dst, u32(regions.size()), regions.data());
    });
    for (const auto& copy : copies) {
        AccessBuffer(dst, copy.dstOffset, copy.size, Stage::eCopy, AccessBit::eTransferWrite);
    }
}

void Runtime::UpdateBuffer(const VideoCore::Buffer* dst, u64 offset, std::span<const u8> data) {
    if (data.empty()) {
        return;
    }
    scheduler.EndRendering();
    if (IsBufferAccessed(dst, offset, data.size(), true)) {
        FlushBarriers();
    }
    constexpr size_t Piece = 32 * 1024; // vkCmdUpdateBuffer takes 64 KiB at most
    for (size_t at = 0; at < data.size(); at += Piece) {
        const auto piece = data.subspan(at, std::min(Piece, data.size() - at));
        scheduler.Record([dst = dst->Handle(), to = offset + at,
                          bytes = scheduler.RecordData(piece)](vk::CommandBuffer cmdbuf) {
            cmdbuf.updateBuffer(dst, to, bytes.size_bytes(), bytes.data());
        });
    }
    AccessBuffer(dst, offset, data.size(), Stage::eClear, AccessBit::eTransferWrite);
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> copies) {
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image upload", *dst};
    bool needs_flush =
        Transit(dst, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite);
    for (const auto& copy : copies) {
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset,
                                        BufferImageCopySize(copy, dst->info.pixel_format));
    }
    if (needs_flush) {
        FlushBarriers();
    }
    scheduler.Record([src = src->Handle(), image = dst->GetImage(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src, image, Layout::eTransferDstOptimal, u32(regions.size()),
                                 regions.data());
    });
    for (const auto& copy : copies) {
        AccessBuffer(src, copy.bufferOffset, BufferImageCopySize(copy, dst->info.pixel_format),
                     Stage::eCopy, AccessBit::eTransferRead);
    }
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
    dst->InvalidateCopySource();
}

void Runtime::CopyBufferToImageSubresource(VideoCore::Image* dst, const VideoCore::Buffer* src,
                                           const VideoCore::SubresourceRange& dst_range,
                                           const vk::BufferImageCopy& copy) {
    if (copy.imageSubresource.mipLevel < dst->host_mip_offset) {
        return;
    }
    vk::BufferImageCopy adj_copy = copy;
    adj_copy.imageSubresource.mipLevel -= dst->host_mip_offset;
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image subresource upload", *dst};
    const u32 size = BufferImageCopySize(adj_copy, dst->info.pixel_format);
    bool needs_flush = Transit(dst, Layout::eTransferDstOptimal, Stage::eCopy,
                               AccessBit::eTransferWrite, dst_range);
    needs_flush |= IsBufferAccessed(src, adj_copy.bufferOffset, size);
    if (needs_flush) {
        FlushBarriers();
    }
    scheduler.Record([src_buf = src->Handle(), image = dst->GetImage(),
                      adj_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src_buf, image, Layout::eTransferDstOptimal, 1, &adj_copy);
    });
    AccessBuffer(src, adj_copy.bufferOffset, size, Stage::eCopy, AccessBit::eTransferRead);
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> copies) {
    boost::container::small_vector<vk::BufferImageCopy, 16> adj_copies;
    if (src->host_mip_offset > 0) {
        for (const auto& c : copies) {
            if (c.imageSubresource.mipLevel < src->host_mip_offset) {
                continue;
            }
            auto a = c;
            a.imageSubresource.mipLevel -= src->host_mip_offset;
            adj_copies.push_back(a);
        }
        if (adj_copies.empty()) {
            return;
        }
        copies = adj_copies;
    }
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image download", *src};
    bool needs_flush =
        Transit(src, Layout::eTransferSrcOptimal, Stage::eCopy, AccessBit::eTransferRead);
    for (const auto& copy : copies) {
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset,
                                        BufferImageCopySize(copy, src->info.pixel_format), true);
    }
    if (needs_flush) {
        FlushBarriers();
    }
    scheduler.Record([image = src->GetImage(), dst = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(image, Layout::eTransferSrcOptimal, dst, u32(regions.size()),
                                 regions.data());
    });
    for (const auto& copy : copies) {
        AccessBuffer(dst, copy.bufferOffset, BufferImageCopySize(copy, src->info.pixel_format),
                     Stage::eCopy, AccessBit::eTransferWrite);
    }
}

void Runtime::PrepareTransfer(VideoCore::Image* src, VideoCore::Image* dst,
                              vk::PipelineStageFlags2 stage, bool extra_flush) {
    scheduler.EndRendering();
    bool needs_flush = Transit(src, Layout::eTransferSrcOptimal, stage, AccessBit::eTransferRead);
    needs_flush |= Transit(dst, Layout::eTransferDstOptimal, stage, AccessBit::eTransferWrite);
    if (extra_flush) {
        FlushBarriers();
    } else if (needs_flush) {
        FlushImageBarriers();
    }
}

void Runtime::CopyImageRegions(VideoCore::Image* src, VideoCore::Image* dst,
                               std::span<const vk::ImageCopy> regions) {
    scheduler.Record([src = src->GetImage(), dst = dst->GetImage(),
                      regions = scheduler.RecordData(regions)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src, Layout::eTransferSrcOptimal, dst, Layout::eTransferDstOptimal,
                         u32(regions.size()), regions.data());
    });
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    static const bool copy_elide_on = [] {
        const char* env = std::getenv("BB_COPY_ELIDE");
        return !(env && env[0] == '0');
    }();
    const bool same_whole_shape =
        src != dst && src->image_uid != 0 &&
        src->info.pixel_format == dst->info.pixel_format &&
        src->info.size == dst->info.size &&
        src->info.num_samples == dst->info.num_samples &&
        src->info.resources.levels == dst->info.resources.levels &&
        src->info.resources.layers == dst->info.resources.layers &&
        src->host_mip_offset == dst->host_mip_offset;
    if (copy_elide_on && same_whole_shape &&
        dst->copied_from_uid == src->image_uid &&
        dst->copied_from_gen == src->content_gen &&
        False(src->flags & VideoCore::ImageFlagBits::Dirty) &&
        False(dst->flags & VideoCore::ImageFlagBits::Dirty)) {
        return;
    }
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan, "image copy between formats {} and {}",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    const auto src_type = DimensionOf(src->info.type);
    const auto dst_type = DimensionOf(dst->info.type);
    const bool copy_stencil = src->info.pixel_format == dst->info.pixel_format &&
                              bool(src->aspect_mask & dst->aspect_mask &
                                   vk::ImageAspectFlagBits::eStencil);
    const vk::ImageAspectFlags src_aspect =
        copy_stencil ? (src->aspect_mask & dst->aspect_mask)
                     : (src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil);
    const vk::ImageAspectFlags dst_aspect =
        copy_stencil ? (src->aspect_mask & dst->aspect_mask)
                     : (dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil);
    const u32 depth =
        dst->info.type == Gcn::ImageType::Color3D ? dst->info.size.depth : src->info.size.depth;
    const u32 levels = std::min(src->info.resources.levels, dst->info.resources.levels);
    const u32 min_mip = std::max<u32>(src->host_mip_offset, dst->host_mip_offset);
    boost::container::small_vector<vk::ImageCopy, 16> regions;
    for (u32 mip = min_mip; mip < levels; ++mip) {
        const u32 width = std::max(src->info.size.width >> mip, 1u);
        const u32 height = std::max(src->info.size.height >> mip, 1u);
        const u32 mip_depth = std::max(depth >> mip, 1u);
        auto [src_layers, dst_layers] = CopyLayers(src->info, dst->info, mip_depth);
        u32 extent_depth = 1;
        if (src_type == vk::ImageType::e2D && dst_type == vk::ImageType::e3D) {
            extent_depth = src_layers; // 2D layers into depth slices
        } else if (src_type == vk::ImageType::e3D && dst_type == vk::ImageType::e2D) {
            extent_depth = dst_layers;
        } else if (src_type == vk::ImageType::e3D) {
            src_layers = dst_layers = 1;
            extent_depth = mip_depth;
        } else {
            src_layers = dst_layers = std::min(src_layers, dst_layers);
        }
        regions.push_back({
            .srcSubresource = {src_aspect, mip - src->host_mip_offset, 0, src_layers},
            .dstSubresource = {dst_aspect, mip - dst->host_mip_offset, 0, dst_layers},
            .extent = {width, height, extent_depth},
        });
    }
    if (regions.empty()) {
        return;
    }
    PrepareTransfer(src, dst, Stage::eCopy);
    CopyImageRegions(src, dst, regions);
    MarkCopied(dst, src->flags & VideoCore::ImageFlagBits::GpuModified);
    if (same_whole_shape) {
        dst->copied_from_uid = src->image_uid;
        dst->copied_from_gen = src->content_gen;
    }
}

void Runtime::CopyImageThroughBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                     const VideoCore::Buffer* buffer, u64 offset) {
    ASSERT(src->info.resources.layers == dst->info.resources.layers &&
           std::min(src->info.resources.levels, dst->info.resources.levels) == 1);
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);
    vk::BufferImageCopy download{
        .bufferOffset = offset,
        .imageSubresource = {src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil, 0, 0,
                             src->info.resources.layers},
        .imageExtent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };
    const u32 size = BufferImageCopySize(download, src->info.pixel_format);
    PrepareTransfer(src, dst, Stage::eCopy, IsBufferAccessed(buffer, offset, size, true));
    vk::BufferImageCopy upload = download;
    upload.imageSubresource.aspectMask = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    scheduler.Record([src = src->GetImage(), dst = dst->GetImage(), buffer = buffer->Handle(),
                      download, upload](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(src, Layout::eTransferSrcOptimal, buffer, download);
        const vk::MemoryBarrier2 written{
            .srcStageMask = Stage::eCopy,
            .srcAccessMask = AccessBit::eTransferWrite,
            .dstStageMask = Stage::eCopy,
            .dstAccessMask = AccessBit::eTransferRead,
        };
        cmdbuf.pipelineBarrier2({
            .dependencyFlags = vk::DependencyFlagBits::eByRegion,
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &written,
        });
        cmdbuf.copyBufferToImage(buffer, dst, Layout::eTransferDstOptimal, upload);
    });
    AccessBuffer(buffer, offset, size, Stage::eCopy,
                 AccessBit::eTransferWrite | AccessBit::eTransferRead);
    MarkCopied(dst, src->flags & VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    if (mip < dst->host_mip_offset) {
        return;
    }
    const u32 dst_shift = dst->info.props.is_block ? 2 : 0;
    const u32 src_shift = src->info.props.is_block ? 2 : 0;
    ASSERT(std::max(dst->info.size.width >> (mip + dst_shift), 1u) ==
           std::max(src->info.size.width >> src_shift, 1u));
    ASSERT(std::max(dst->info.size.height >> (mip + dst_shift), 1u) ==
           std::max(src->info.size.height >> src_shift, 1u));
    ASSERT(std::max(dst->info.mips_layout[mip].pitch >> dst_shift, 1u) ==
           std::max(src->info.pitch >> src_shift, 1u));
    const auto [src_layers, dst_layers] = CopyLayers(src->info, dst->info, src->info.size.depth);
    const u32 dst_w = std::max(dst->info.size.width >> mip, 1u);
    const u32 dst_h = std::max(dst->info.size.height >> mip, 1u);
    const vk::ImageCopy region{
        .srcSubresource = {src->aspect_mask, 0, 0, src_layers},
        .dstSubresource = {dst->aspect_mask, mip - dst->host_mip_offset, slice, dst_layers},
        .extent = {std::min(src->info.size.width, dst_w), std::min(src->info.size.height, dst_h),
                   src->info.size.depth},
    };
    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);
    PrepareTransfer(src, dst, Stage::eCopy);
    CopyImageRegions(src, dst, {&region, 1});
    MarkCopied(dst, src->flags & VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyImageSubresource(VideoCore::Image* src, VideoCore::Image* dst,
                                   const VideoCore::SubresourceRange& src_range,
                                   const VideoCore::SubresourceRange& dst_range,
                                   const vk::ImageCopy& region) {
    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image subresource copy", *dst};
    if (src == dst && src_range.base.level == dst_range.base.level &&
        src_range.base.layer == dst_range.base.layer) {
        if (Transit(src, Layout::eGeneral, Stage::eCopy,
                    AccessBit::eTransferRead | AccessBit::eTransferWrite, src_range)) {
            FlushImageBarriers();
        }
        scheduler.Record([img = src->GetImage(), region](vk::CommandBuffer cmdbuf) {
            cmdbuf.copyImage(img, Layout::eGeneral, img, Layout::eGeneral, 1, &region);
        });
    } else {
        bool needs_flush =
            Transit(src, Layout::eTransferSrcOptimal, Stage::eCopy, AccessBit::eTransferRead,
                    src_range);
        needs_flush |=
            Transit(dst, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite,
                    dst_range);
        if (needs_flush) {
            FlushImageBarriers();
        }
        CopyImageRegions(src, dst, std::span{&region, 1});
    }
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyImageSubresources(VideoCore::Image* src, VideoCore::Image* dst,
                                    std::span<const VideoCore::SubresourceRange> src_ranges,
                                    std::span<const VideoCore::SubresourceRange> dst_ranges,
                                    std::span<const vk::ImageCopy> regions) {
    if (regions.empty()) {
        return;
    }
    if (regions.size() == 1) {
        CopyImageSubresource(src, dst, src_ranges[0], dst_ranges[0], regions[0]);
        return;
    }
    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image subresource copy", *dst};
    bool needs_flush = false;
    for (size_t i = 0; i < regions.size(); ++i) {
        needs_flush |=
            Transit(src, Layout::eTransferSrcOptimal, Stage::eCopy, AccessBit::eTransferRead,
                    src_ranges[i]);
        needs_flush |=
            Transit(dst, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite,
                    dst_ranges[i]);
    }
    if (needs_flush) {
        FlushImageBarriers();
    }
    CopyImageRegions(src, dst, regions);
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        if (instance.IsMaintenance8Supported() ||
            src->info.props.is_depth == dst->info.props.is_depth) {
            CopyImage(src, dst);
            return;
        }
        // D4 (M2-5): Depth -> R32F/R32UI color compute fallback without maintenance8 avoids
        // allocating a 128 MiB DeviceLocal staging buffer and two buffer-copy round-trips.
        if (src->info.props.is_depth && !dst->info.props.is_depth &&
            src->info.size.width == dst->info.size.width &&
            src->info.size.height == dst->info.size.height &&
            src->info.resources.levels == 1 && dst->info.resources.levels == 1 &&
            src->info.resources.layers == 1 && dst->info.resources.layers == 1 &&
            (dst->usage_flags & vk::ImageUsageFlagBits::eStorage) &&
            (dst->info.pixel_format == vk::Format::eR32Sfloat ||
             dst->info.pixel_format == vk::Format::eR32Uint)) {
            scheduler.EndRendering();
            bool needs_flush = Transit(src, Layout::eShaderReadOnlyOptimal, Stage::eComputeShader,
                                       AccessBit::eShaderRead);
            needs_flush |= Transit(dst, Layout::eGeneral, Stage::eComputeShader,
                                   AccessBit::eShaderStorageWrite);
            if (needs_flush) {
                FlushBarriers();
            }
            blitter->DepthToColorCompute(dst->info.size.width, dst->info.size.height,
                                         src->info.pixel_format, dst->info.pixel_format,
                                         src->GetImage(), dst->GetImage());
            MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
            return;
        }
        // Depth and color images cannot be copied into each other without maintenance8.
        constexpr size_t CopyBufferSize = 128_MB;
        const auto staging = staging_pool.Request(CopyBufferSize, VideoCore::MemoryType::DeviceLocal);
        CopyImageThroughBuffer(src, dst, staging.buffer, staging.offset);
        return;
    }
    if (src->info.num_samples == 1 && dst->info.props.is_depth) {
        // A draw puts the source's channels into the samples of the destination.
        bool needs_flush = Transit(src, Layout::eShaderReadOnlyOptimal, Stage::eFragmentShader,
                                   AccessBit::eShaderRead);
        needs_flush |= Transit(dst, Layout::eDepthStencilAttachmentOptimal,
                               Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                               AccessBit::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }
        blitter->ColorAsMsDepth(dst->info.size.width, dst->info.size.height,
                                dst->info.num_samples, src->info.pixel_format,
                                dst->info.pixel_format, src->GetImage(), dst->GetImage());
        return;
    }
    LOG_WARNING(Render_Vulkan, "copy between multisampled color and depth images: not done");
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& range) {
    PrepareTransfer(src, dst, Stage::eCopy);
    const vk::ImageSubresourceLayers layers{src->aspect_mask & dst->aspect_mask, 0,
                                            range.base.layer, range.extent.layers};
    const vk::ImageCopy region{
        .srcSubresource = layers,
        .dstSubresource = layers,
        .extent = {dst->info.size.width, dst->info.size.height, 1},
    };
    CopyImageRegions(src, dst, {&region, 1});
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    SetBackingSamples(dst, 1, false);
    const bool resolve = src->backing->num_samples != 1;
    PrepareTransfer(src, dst, resolve ? Stage::eResolve : Stage::eCopy);
    const auto [src_layers, dst_layers] = CopyLayers(src->info, dst->info, 1);
    const vk::ImageSubresourceLayers src_layers_info{vk::ImageAspectFlagBits::eColor, 0,
                                                     src_range.base.layer, src_layers};
    const vk::ImageSubresourceLayers dst_layers_info{vk::ImageAspectFlagBits::eColor, 0,
                                                     dst_range.base.layer, dst_layers};
    const vk::Extent3D extent{src->info.size.width, src->info.size.height, 1};
    if (resolve) {
        scheduler.Record([src = src->GetImage(), dst = dst->GetImage(),
                          region = vk::ImageResolve{.srcSubresource = src_layers_info,
                                                    .dstSubresource = dst_layers_info,
                                                    .extent = extent}](vk::CommandBuffer cmdbuf) {
            cmdbuf.resolveImage(src, Layout::eTransferSrcOptimal, dst, Layout::eTransferDstOptimal,
                                region);
        });
    } else {
        const vk::ImageCopy region{
            .srcSubresource = src_layers_info,
            .dstSubresource = dst_layers_info,
            .extent = extent,
        };
        CopyImageRegions(src, dst, {&region, 1});
    }
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

namespace {

bool LazyClearEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_LAZY_CLEAR");
        return !env || env[0] != '0';
    }();
    return enabled;
}

} // namespace

void Runtime::FlushPendingClear(VideoCore::Image* dst) {
    if (!dst || !dst->backing || !dst->backing->HasPendingClear()) {
        return;
    }
    const auto pc = dst->backing->pending_clear;
    dst->backing->pending_clear = {};
    const VideoCore::SubresourceRange range{
        .base = {.level = pc.base_level, .layer = pc.base_layer},
        .extent = {.levels = pc.level_count, .layers = pc.layer_count},
    };
    scheduler.EndRendering();
    if (pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::Color) {
        vk::ClearValue value{};
        value.color.uint32 = pc.color;
        if (scene_targets) {
            scene_targets->BeginClear(*dst, range);
        }
        if (Transit(dst, Layout::eTransferDstOptimal, Stage::eClear, AccessBit::eTransferWrite,
                    range)) {
            FlushImageBarriers();
        }
        const u32 mip_off = dst->host_mip_offset;
        const u32 host_levels = dst->HostMipLevels();
        const u32 vk_base_mip =
            range.base.level > mip_off ? std::min(range.base.level - mip_off, host_levels - 1u) : 0u;
        const u32 vk_level_count = std::clamp(range.extent.levels, 1u, host_levels - vk_base_mip);
        const vk::ImageSubresourceRange vk_range{vk::ImageAspectFlagBits::eColor, vk_base_mip,
                                                 vk_level_count, range.base.layer,
                                                 range.extent.layers};
        scheduler.Record([image = dst->GetImage(), color = value.color,
                          vk_range](vk::CommandBuffer cmdbuf) {
            cmdbuf.clearColorImage(image, Layout::eTransferDstOptimal, color, vk_range);
        });
        if (scene_targets) {
            scene_targets->EndClear(*dst, range, value.color);
        }
    } else if (pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::DepthStencil) {
        vk::ImageAspectFlags aspect{};
        if (pc.ds_aspect_mask & 1u) {
            aspect |= vk::ImageAspectFlagBits::eDepth;
        }
        if (pc.ds_aspect_mask & 2u) {
            aspect |= vk::ImageAspectFlagBits::eStencil;
        }
        aspect &= dst->aspect_mask;
        if (!aspect) {
            return;
        }
        if (Transit(dst, Layout::eTransferDstOptimal, Stage::eClear, AccessBit::eTransferWrite,
                    range)) {
            FlushImageBarriers();
        }
        const vk::ImageSubresourceRange vk_range{aspect, range.base.level, range.extent.levels,
                                                 range.base.layer, range.extent.layers};
        const vk::ClearDepthStencilValue val{pc.depth, pc.stencil};
        scheduler.Record([image = dst->GetImage(), val, vk_range](vk::CommandBuffer cmdbuf) {
            cmdbuf.clearDepthStencilImage(image, Layout::eTransferDstOptimal, val, vk_range);
        });
    }
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& value) {
    scheduler.EndRendering();
    if (LazyClearEnabled() && dst && dst->backing && !dst->scene_proxy &&
        range.extent.levels == 1u && range.extent.layers == 1u && !dst->info.props.is_block &&
        dst->info.type != Gcn::ImageType::Color3D &&
        (!scene_targets || !scene_targets->Reduced())) {
        using PC = VideoCore::Image::BackingImage::PendingClear;
        auto& pc = dst->backing->pending_clear;
        if (pc.kind != PC::Kind::None &&
            !(pc.kind == PC::Kind::Color && pc.base_level == range.base.level &&
              pc.base_layer == range.base.layer && pc.level_count == 1u && pc.layer_count == 1u)) {
            FlushPendingClear(dst);
        }
        pc.kind = PC::Kind::Color;
        pc.ds_aspect_mask = 0u;
        pc.base_level = static_cast<u16>(range.base.level);
        pc.base_layer = static_cast<u16>(range.base.layer);
        pc.level_count = 1u;
        pc.layer_count = 1u;
        pc.color = value.color.uint32;
        MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
        return;
    }
    if (scene_targets && scene_targets->TryClearColor(*dst, range, value.color)) {
        MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
        return;
    }
    if (scene_targets) {
        scene_targets->BeginClear(*dst, range);
    }
    if (Transit(dst, Layout::eTransferDstOptimal, Stage::eClear, AccessBit::eTransferWrite,
                range)) {
        FlushImageBarriers();
    }
    const u32 mip_off = dst->host_mip_offset;
    const u32 host_levels = dst->HostMipLevels();
    const u32 vk_base_mip =
        range.base.level > mip_off ? std::min(range.base.level - mip_off, host_levels - 1u) : 0u;
    const u32 vk_level_count = std::clamp(range.extent.levels, 1u, host_levels - vk_base_mip);
    const vk::ImageSubresourceRange vk_range{vk::ImageAspectFlagBits::eColor, vk_base_mip,
                                             vk_level_count, range.base.layer,
                                             range.extent.layers};
    scheduler.Record([image = dst->GetImage(), color = value.color,
                      vk_range](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearColorImage(image, Layout::eTransferDstOptimal, color, vk_range);
    });
    if (scene_targets) {
        scene_targets->EndClear(*dst, range, value.color);
    }
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::ZeroInitializeImage(VideoCore::Image* dst, std::optional<u32> skip_full_mip) {
    if (!dst || dst->info.resources.levels == 0 || dst->info.resources.layers == 0) {
        return;
    }
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image zero init", *dst};
    const bool is_3d = DimensionOf(dst->info.type) == vk::ImageType::e3D;
    const u32 mip_off = dst->host_mip_offset;
    const u32 levels = dst->HostMipLevels();
    const u32 layers = is_3d ? 1u : dst->info.resources.layers;

    if (dst->info.props.is_depth) {
        if (Transit(dst, Layout::eTransferDstOptimal, Stage::eClear, AccessBit::eTransferWrite)) {
            FlushImageBarriers();
        }
        const vk::ClearDepthStencilValue zero_ds{0.0f, 0u};
        const vk::ImageSubresourceRange vk_range{dst->aspect_mask, 0u, levels, 0u, layers};
        scheduler.Record([image = dst->GetImage(), zero_ds, vk_range](vk::CommandBuffer cmdbuf) {
            cmdbuf.clearDepthStencilImage(image, Layout::eTransferDstOptimal, zero_ds, vk_range);
        });
        return;
    }

    if (!dst->info.props.is_block) {
        if (Transit(dst, Layout::eTransferDstOptimal, Stage::eClear, AccessBit::eTransferWrite)) {
            FlushImageBarriers();
        }
        const vk::ClearColorValue zero_color{};
        const vk::ImageSubresourceRange vk_range{
            dst->aspect_mask & vk::ImageAspectFlagBits::eColor, 0u, levels, 0u, layers};
        scheduler.Record([image = dst->GetImage(), zero_color, vk_range](vk::CommandBuffer cmdbuf) {
            cmdbuf.clearColorImage(image, Layout::eTransferDstOptimal, zero_color, vk_range);
        });
        return;
    }

    // Block-compressed formats (`BC1..BC7`, where `VUID-vkCmdClearColorImage-image-00007` forbids
    // `vkCmdClearColorImage` and `0xFFFF` in uninitialized `BC6H` VRAM decodes to `NaN`): copy
    // zeroes from a persistent `DEVICE_LOCAL` `zero_clear_buffer` across all unskipped mips.
    const auto block = vk::blockExtent(dst->info.pixel_format);
    const u32 block_size = vk::blockSize(dst->info.pixel_format);
    const vk::ImageAspectFlags aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    constexpr u64 kDefaultZeroBufBytes = 16ULL << 20; // 16 MiB covers up to 4096x4096 BC7/BC6H

    boost::container::small_vector<vk::BufferImageCopy, 32> regions;
    u64 max_region_bytes = 0;
    for (u32 m = 0; m < levels; ++m) {
        const u32 guest_m = m + mip_off;
        if (skip_full_mip && *skip_full_mip == guest_m && layers == 1u) {
            continue;
        }
        const u32 mw = std::max(1u, dst->info.size.width >> guest_m);
        const u32 mh = std::max(1u, dst->info.size.height >> guest_m);
        const u32 md = is_3d ? std::max(1u, dst->info.size.depth >> guest_m) : 1u;
        const u32 w_blocks = (mw + block[0] - 1u) / block[0];
        const u32 h_blocks = (mh + block[1] - 1u) / block[1];
        const u64 mip_slice_bytes =
            u64(w_blocks) * u64(h_blocks) * u64(md) * u64(block_size);
        if (layers > 1u && mip_slice_bytes * u64(layers) > kDefaultZeroBufBytes) {
            max_region_bytes = std::max(max_region_bytes, mip_slice_bytes);
            for (u32 l = 0; l < layers; ++l) {
                regions.push_back(vk::BufferImageCopy{
                    .bufferOffset = 0,
                    .bufferRowLength = 0,
                    .bufferImageHeight = 0,
                    .imageSubresource = {aspect, m, l, 1u},
                    .imageOffset = {0, 0, 0},
                    .imageExtent = {mw, mh, md},
                });
            }
        } else {
            max_region_bytes = std::max(max_region_bytes, mip_slice_bytes * u64(layers));
            regions.push_back(vk::BufferImageCopy{
                .bufferOffset = 0,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {aspect, m, 0u, layers},
                .imageOffset = {0, 0, 0},
                .imageExtent = {mw, mh, md},
            });
        }
    }

    if (regions.empty() || max_region_bytes == 0) {
        if (Transit(dst, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite)) {
            FlushImageBarriers();
        }
        return;
    }

    if (!zero_clear_buffer || zero_clear_buffer->SizeBytes() < max_region_bytes) {
        if (zero_clear_buffer) {
            retired_zero_clear_buffers.push_back(std::move(zero_clear_buffer));
        }
        const u64 alloc_bytes =
            std::max<u64>(kDefaultZeroBufBytes, std::bit_ceil(max_region_bytes));
        zero_clear_buffer = std::make_unique<VideoCore::Buffer>(
            instance, VAddr{0}, alloc_bytes, VideoCore::MemoryType::DeviceLocal, "ZeroClearBuffer");
        FillBuffer(zero_clear_buffer.get(), 0, alloc_bytes, 0u);
    }

    bool needs_flush =
        Transit(dst, Layout::eTransferDstOptimal, Stage::eCopy, AccessBit::eTransferWrite);
    needs_flush |= IsBufferAccessed(zero_clear_buffer.get(), 0, max_region_bytes);
    if (needs_flush) {
        FlushBarriers();
    }
    scheduler.Record([src_buf = zero_clear_buffer->Handle(), image = dst->GetImage(),
                      copies = scheduler.RecordData(std::span<const vk::BufferImageCopy>{
                          regions.data(), regions.size()})](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src_buf, image, Layout::eTransferDstOptimal, u32(copies.size()),
                                 copies.data());
    });
    AccessBuffer(zero_clear_buffer.get(), 0, max_region_bytes, Stage::eCopy,
                 AccessBit::eTransferRead);
}

void Runtime::ClearDepthStencilImage(VideoCore::Image* dst,
                                     const VideoCore::SubresourceRange& range,
                                     vk::ImageAspectFlags aspect,
                                     const vk::ClearDepthStencilValue& value) {
    aspect &= dst->aspect_mask;
    if (!aspect) {
        return;
    }
    scheduler.EndRendering();
    if (LazyClearEnabled() && dst && dst->backing && !dst->scene_proxy &&
        range.extent.levels == 1u && range.extent.layers == 1u &&
        (!scene_targets || !scene_targets->Reduced())) {
        using PC = VideoCore::Image::BackingImage::PendingClear;
        auto& pc = dst->backing->pending_clear;
        const bool same_slot =
            (pc.kind == PC::Kind::DepthStencil && pc.base_level == range.base.level &&
             pc.base_layer == range.base.layer && pc.level_count == 1u && pc.layer_count == 1u);
        if (pc.kind != PC::Kind::None && !same_slot) {
            FlushPendingClear(dst);
        }
        if (!same_slot) {
            pc.kind = PC::Kind::DepthStencil;
            pc.ds_aspect_mask = 0u;
            pc.base_level = static_cast<u16>(range.base.level);
            pc.base_layer = static_cast<u16>(range.base.layer);
            pc.level_count = 1u;
            pc.layer_count = 1u;
        }
        if (bool(aspect & vk::ImageAspectFlagBits::eDepth)) {
            pc.ds_aspect_mask |= 1u;
            pc.depth = value.depth;
        }
        if (bool(aspect & vk::ImageAspectFlagBits::eStencil)) {
            pc.ds_aspect_mask |= 2u;
            pc.stencil = value.stencil;
        }
        MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
        return;
    }
    if (scene_targets && scene_targets->TryClearDepthStencil(*dst, range, aspect, value)) {
        MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
        return;
    }
    if (Transit(dst, Layout::eTransferDstOptimal, Stage::eClear, AccessBit::eTransferWrite,
                range)) {
        FlushImageBarriers();
    }
    const vk::ImageSubresourceRange vk_range{aspect, range.base.level, range.extent.levels,
                                             range.base.layer, range.extent.layers};
    scheduler.Record([image = dst->GetImage(), value, vk_range](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearDepthStencilImage(image, Layout::eTransferDstOptimal, value, vk_range);
    });
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::ClearDepthStencilQuadrants(VideoCore::Image* dst, vk::ImageView depth_view,
                                         const VideoCore::SubresourceRange& range,
                                         vk::ImageAspectFlags aspect,
                                         const vk::ClearDepthStencilValue& value,
                                         u32 quadrant_mask) {
    aspect &= dst->aspect_mask;
    quadrant_mask &= 0xFu;
    if (!aspect || !depth_view || quadrant_mask == 0u) {
        return;
    }
    if (quadrant_mask == 0xFu) {
        ClearDepthStencilImage(dst, range, aspect, value);
        return;
    }

    const u32 w = dst->backing ? dst->backing->image.image_ci.extent.width : dst->info.size.width;
    const u32 h = dst->backing ? dst->backing->image.image_ci.extent.height : dst->info.size.height;
    const u32 hw = w >> 1;
    const u32 hh = h >> 1;
    const u32 rw = w - hw;
    const u32 rh = h - hh;
    if (hw == 0u || hh == 0u || range.extent.layers == 0u) {
        ClearDepthStencilImage(dst, range, aspect, value);
        return;
    }

    std::array<vk::ClearRect, 2> rects{};
    u32 rect_count = 0u;
    const u32 top_mask = quadrant_mask & 0x3u;
    if (top_mask == 0x3u) {
        rects[rect_count++] = vk::ClearRect{
            .rect = {.offset = {0, 0}, .extent = {w, hh}},
            .baseArrayLayer = 0u,
            .layerCount = range.extent.layers,
        };
    } else if (top_mask == 0x1u) {
        rects[rect_count++] = vk::ClearRect{
            .rect = {.offset = {0, 0}, .extent = {hw, hh}},
            .baseArrayLayer = 0u,
            .layerCount = range.extent.layers,
        };
    } else if (top_mask == 0x2u) {
        rects[rect_count++] = vk::ClearRect{
            .rect = {.offset = {static_cast<s32>(hw), 0}, .extent = {rw, hh}},
            .baseArrayLayer = 0u,
            .layerCount = range.extent.layers,
        };
    }

    const u32 bot_mask = (quadrant_mask >> 2) & 0x3u;
    if (bot_mask == 0x3u) {
        rects[rect_count++] = vk::ClearRect{
            .rect = {.offset = {0, static_cast<s32>(hh)}, .extent = {w, rh}},
            .baseArrayLayer = 0u,
            .layerCount = range.extent.layers,
        };
    } else if (bot_mask == 0x1u) {
        rects[rect_count++] = vk::ClearRect{
            .rect = {.offset = {0, static_cast<s32>(hh)}, .extent = {hw, rh}},
            .baseArrayLayer = 0u,
            .layerCount = range.extent.layers,
        };
    } else if (bot_mask == 0x2u) {
        rects[rect_count++] = vk::ClearRect{
            .rect = {.offset = {static_cast<s32>(hw), static_cast<s32>(hh)}, .extent = {rw, rh}},
            .baseArrayLayer = 0u,
            .layerCount = range.extent.layers,
        };
    }

    scheduler.EndRendering();
    const bool has_stencil = dst->info.props.has_stencil;
    const auto layout = has_stencil ? Layout::eDepthStencilAttachmentOptimal
                                    : Layout::eDepthAttachmentOptimal;
    if (Transit(dst, layout, Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                AccessBit::eDepthStencilAttachmentWrite | AccessBit::eDepthStencilAttachmentRead,
                range)) {
        FlushImageBarriers();
    }

    const vk::ClearValue clear_val{.depthStencil = value};
    scheduler.Record([depth_view, layout, aspect, clear_val, rects, rect_count, w, h,
                      layers = range.extent.layers, has_stencil](vk::CommandBuffer cmdbuf) {
        const vk::RenderingAttachmentInfo att_info{
            .imageView = depth_view,
            .imageLayout = layout,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo rendering_info{
            .renderArea = {.offset = {0, 0}, .extent = {w, h}},
            .layerCount = layers,
            .pDepthAttachment = &att_info,
            .pStencilAttachment = has_stencil ? &att_info : nullptr,
        };
        const vk::ClearAttachment clear_att{
            .aspectMask = aspect,
            .colorAttachment = 0u,
            .clearValue = clear_val,
        };
        cmdbuf.beginRendering(rendering_info);
        cmdbuf.clearAttachments(clear_att,
                                std::span<const vk::ClearRect>(rects.data(), rect_count));
        cmdbuf.endRendering();

        const vk::MemoryBarrier2 post_barrier{
            .srcStageMask = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
            .srcAccessMask = AccessBit::eDepthStencilAttachmentWrite,
            .dstStageMask = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
            .dstAccessMask = AccessBit::eDepthStencilAttachmentRead |
                             AccessBit::eDepthStencilAttachmentWrite,
        };
        cmdbuf.pipelineBarrier2({
            .dependencyFlags = vk::DependencyFlagBits::eByRegion,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_barrier,
        });
    });
    MarkCopied(dst, VideoCore::ImageFlagBits::GpuModified);
}

void Runtime::ResetCsmDynamicFrame() noexcept {
    csm_dyn_atlas.active_quad_mask = 0u;
    csm_dyn_atlas.valid_quad_mask = 0u;
    csm_dyn_atlas.draw_count = 0u;
    csm_dyn_atlas.redirect_active.store(false, std::memory_order_release);
    csm_dyn_atlas.sampled_ready = false;
}

bool Runtime::BeginCsmDynamicFrame(VideoCore::Image* live_csm,
                                   const vk::ClearDepthStencilValue& clear_val,
                                   u32 dyn_quad_mask,
                                   u32 dyn_keep_mask) {
    const u32 prev_draw_count = csm_dyn_atlas.draw_count;
    const u32 prev_valid_quads = csm_dyn_atlas.valid_quad_mask;
    const u64 prev_live_addr = csm_dyn_atlas.live_guest_address;
    csm_dyn_atlas.active_quad_mask = 0u;
    csm_dyn_atlas.draw_count = 0u;
    csm_dyn_atlas.redirect_active.store(false, std::memory_order_release);
    csm_dyn_atlas.sampled_ready = false;

    dyn_quad_mask &= 0x0Cu;
    dyn_keep_mask &= dyn_quad_mask;
    if (instance.IsLowVramDevice() || !live_csm || !live_csm->backing || dyn_quad_mask == 0u) {
        return false;
    }
    const auto& src_ci = live_csm->backing->image.image_ci;
    const vk::ImageAspectFlags aspect = live_csm->aspect_mask & vk::ImageAspectFlagBits::eDepth;
    if (!aspect || src_ci.samples != vk::SampleCountFlagBits::e1) {
        return false;
    }
    static constexpr u32 kCsmDynSize = 2048u;
    const bool need_recreate =
        !csm_dyn_atlas.image || !csm_dyn_atlas.view || csm_dyn_atlas.format != src_ci.format ||
        csm_dyn_atlas.width != kCsmDynSize || csm_dyn_atlas.height != kCsmDynSize ||
        csm_dyn_atlas.aspect_mask != aspect;
    if (need_recreate) {
        RetireCsmDynamicAtlas();
        const vk::ImageCreateInfo ci{
            .imageType = vk::ImageType::e2D,
            .format = src_ci.format,
            .extent = {kCsmDynSize, kCsmDynSize, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eDepthStencilAttachment |
                     vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        const VkImageCreateInfo vk_ci = ci;
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            .priority = 0.75f,
        };
        VkImage created_img{};
        VmaAllocation created_alloc{};
        VmaAllocationInfo alloc_info{};
        const VkResult res = vmaCreateImage(instance.GetAllocator(), &vk_ci, &alloc_ci,
                                            &created_img, &created_alloc, &alloc_info);
        if (res != VK_SUCCESS || !created_img) {
            g_csm_static_cache_low_vram.store(true, std::memory_order_relaxed);
            csm_dyn_atlas.far_redirect_possible.store(false, std::memory_order_release);
            return false;
        }
        const vk::ImageViewCreateInfo view_ci{
            .image = created_img,
            .viewType = vk::ImageViewType::e2D,
            .format = src_ci.format,
            .subresourceRange = {aspect, 0u, 1u, 0u, 1u},
        };
        vk::ImageView created_view{};
        if (instance.GetDevice().createImageView(&view_ci, nullptr, &created_view) !=
                vk::Result::eSuccess ||
            !created_view) {
            vmaDestroyImage(instance.GetAllocator(), created_img, created_alloc);
            g_csm_static_cache_low_vram.store(true, std::memory_order_relaxed);
            csm_dyn_atlas.far_redirect_possible.store(false, std::memory_order_release);
            return false;
        }
        BbStats::vk_image_bytes.fetch_add(alloc_info.size, std::memory_order_relaxed);
        csm_dyn_atlas.image = created_img;
        csm_dyn_atlas.view = created_view;
        csm_dyn_atlas.allocation = created_alloc;
        csm_dyn_atlas.size_bytes = alloc_info.size;
        csm_dyn_atlas.format = src_ci.format;
        csm_dyn_atlas.width = kCsmDynSize;
        csm_dyn_atlas.height = kCsmDynSize;
        csm_dyn_atlas.aspect_mask = aspect;
        csm_dyn_atlas.layout = Layout::eUndefined;
    }

    const vk::Image dyn_img = csm_dyn_atlas.image;
    const Layout prev_layout = csm_dyn_atlas.layout;
    const vk::ImageSubresourceRange dyn_range{aspect, 0u, 1u, 0u, 1u};
    const bool can_preserve = !need_recreate && prev_layout != Layout::eUndefined &&
                              prev_live_addr == live_csm->info.guest_address &&
                              (prev_valid_quads & dyn_keep_mask) == dyn_keep_mask;
    const u32 effective_keep = can_preserve ? dyn_keep_mask : 0u;
    const u32 dyn_clear_mask = dyn_quad_mask & ~effective_keep;

    if (dyn_clear_mask == 0u && effective_keep != 0u) {
        // 60 Hz far-cascade cadence: both Q2 and Q3 preserve their recent dynamic shadows this
        // frame — skip clearing and keep CsmDynamicAtlas directly ready for lighting reads.
        if (prev_layout != Layout::eShaderReadOnlyOptimal) {
            BeforeImageAccess();
            scheduler.EndRendering();
            scheduler.Record([dyn_img, prev_layout, dyn_range](vk::CommandBuffer cmdbuf) {
                const vk::PipelineStageFlags2 src_stage =
                    (prev_layout == Layout::eDepthAttachmentOptimal)
                        ? (Stage::eEarlyFragmentTests | Stage::eLateFragmentTests)
                        : Stage::eClear;
                const vk::AccessFlags2 src_access =
                    (prev_layout == Layout::eDepthAttachmentOptimal)
                        ? AccessBit::eDepthStencilAttachmentWrite
                        : AccessBit::eTransferWrite;
                const vk::ImageMemoryBarrier2 barrier{
                    .srcStageMask = src_stage,
                    .srcAccessMask = src_access,
                    .dstStageMask = Stage::eFragmentShader,
                    .dstAccessMask = AccessBit::eShaderSampledRead,
                    .oldLayout = prev_layout,
                    .newLayout = Layout::eShaderReadOnlyOptimal,
                    .image = dyn_img,
                    .subresourceRange = dyn_range,
                };
                cmdbuf.pipelineBarrier2({
                    .imageMemoryBarrierCount = 1u,
                    .pImageMemoryBarriers = &barrier,
                });
            });
            csm_dyn_atlas.layout = Layout::eShaderReadOnlyOptimal;
        }
        csm_dyn_atlas.live_guest_address = live_csm->info.guest_address;
        csm_dyn_atlas.active_quad_mask = dyn_quad_mask;
        csm_dyn_atlas.valid_quad_mask = dyn_quad_mask;
        csm_dyn_atlas.draw_count = prev_draw_count;
        csm_dyn_atlas.sampled_ready = (prev_draw_count > 0u);
        return true;
    }

    BeforeImageAccess();
    scheduler.EndRendering();

    if (effective_keep != 0u && dyn_clear_mask != 0u) {
        // 60 Hz far-cascade cadence: clear ONLY the 1 updated quadrant (1024x1024) inside
        // CsmDynamicAtlas while preserving the other far quadrant untouched for lighting reads.
        const u32 hw = csm_dyn_atlas.width >> 1;
        const u32 hh = csm_dyn_atlas.height >> 1;
        const vk::ClearRect rect{
            .rect =
                {
                    .offset = {static_cast<s32>((dyn_clear_mask & 0x08u) ? hw : 0u),
                               static_cast<s32>(hh)},
                    .extent = {hw, hh},
                },
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        };
        const vk::ImageView dyn_view = csm_dyn_atlas.view;
        const u32 dyn_w = csm_dyn_atlas.width;
        const u32 dyn_h = csm_dyn_atlas.height;
        const vk::ClearValue vk_cv{.depthStencil = clear_val};
        scheduler.Record([dyn_img, dyn_view, prev_layout, dyn_range, aspect, vk_cv, rect, dyn_w,
                          dyn_h](vk::CommandBuffer cmdbuf) {
            if (prev_layout != Layout::eDepthAttachmentOptimal) {
                vk::PipelineStageFlags2 src_stage = Stage::eNone;
                vk::AccessFlags2 src_access = AccessBit::eNone;
                if (prev_layout == Layout::eShaderReadOnlyOptimal) {
                    src_stage = Stage::eFragmentShader;
                    src_access = AccessBit::eShaderSampledRead;
                } else if (prev_layout == Layout::eTransferDstOptimal) {
                    src_stage = Stage::eClear;
                    src_access = AccessBit::eTransferWrite;
                }
                const vk::ImageMemoryBarrier2 pre{
                    .srcStageMask = src_stage,
                    .srcAccessMask = src_access,
                    .dstStageMask = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                    .dstAccessMask = AccessBit::eDepthStencilAttachmentRead |
                                     AccessBit::eDepthStencilAttachmentWrite,
                    .oldLayout = prev_layout,
                    .newLayout = Layout::eDepthAttachmentOptimal,
                    .image = dyn_img,
                    .subresourceRange = dyn_range,
                };
                cmdbuf.pipelineBarrier2({
                    .imageMemoryBarrierCount = 1u,
                    .pImageMemoryBarriers = &pre,
                });
            }
            const vk::RenderingAttachmentInfo att_info{
                .imageView = dyn_view,
                .imageLayout = Layout::eDepthAttachmentOptimal,
                .loadOp = vk::AttachmentLoadOp::eLoad,
                .storeOp = vk::AttachmentStoreOp::eStore,
            };
            const vk::RenderingInfo ri{
                .renderArea = {.offset = {0, 0}, .extent = {dyn_w, dyn_h}},
                .layerCount = 1u,
                .pDepthAttachment = &att_info,
            };
            const vk::ClearAttachment clear_att{
                .aspectMask = aspect,
                .colorAttachment = 0u,
                .clearValue = vk_cv,
            };
            cmdbuf.beginRendering(ri);
            cmdbuf.clearAttachments(clear_att, rect);
            cmdbuf.endRendering();
            const vk::MemoryBarrier2 post{
                .srcStageMask = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                .srcAccessMask = AccessBit::eDepthStencilAttachmentWrite,
                .dstStageMask = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
                .dstAccessMask = AccessBit::eDepthStencilAttachmentRead |
                                 AccessBit::eDepthStencilAttachmentWrite,
            };
            cmdbuf.pipelineBarrier2({
                .dependencyFlags = vk::DependencyFlagBits::eByRegion,
                .memoryBarrierCount = 1u,
                .pMemoryBarriers = &post,
            });
        });
        csm_dyn_atlas.layout = Layout::eDepthAttachmentOptimal;
        csm_dyn_atlas.live_guest_address = live_csm->info.guest_address;
        csm_dyn_atlas.active_quad_mask = dyn_quad_mask;
        csm_dyn_atlas.valid_quad_mask = dyn_quad_mask;
        // Keep draw_count >= 1 when preserving a populated quadrant so SetCsmDynamicRedirect(false)
        // always transitions back to eShaderReadOnlyOptimal even if the cleared quadrant has 0 draws.
        csm_dyn_atlas.draw_count = prev_draw_count > 0u ? 1u : 0u;
        return true;
    }

    scheduler.Record([dyn_img, prev_layout, dyn_range, clear_val](vk::CommandBuffer cmdbuf) {
        vk::PipelineStageFlags2 src_stage = Stage::eNone;
        vk::AccessFlags2 src_access = AccessBit::eNone;
        if (prev_layout == Layout::eShaderReadOnlyOptimal) {
            src_stage = Stage::eFragmentShader;
            src_access = AccessBit::eShaderSampledRead;
        } else if (prev_layout == Layout::eDepthAttachmentOptimal) {
            src_stage = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests;
            src_access = AccessBit::eDepthStencilAttachmentWrite;
        } else if (prev_layout == Layout::eTransferDstOptimal) {
            src_stage = Stage::eClear;
            src_access = AccessBit::eTransferWrite;
        }
        const vk::ImageMemoryBarrier2 pre{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = Stage::eClear,
            .dstAccessMask = AccessBit::eTransferWrite,
            .oldLayout = prev_layout,
            .newLayout = Layout::eTransferDstOptimal,
            .image = dyn_img,
            .subresourceRange = dyn_range,
        };
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &pre,
        });
        cmdbuf.clearDepthStencilImage(dyn_img, Layout::eTransferDstOptimal, &clear_val, 1u,
                                      &dyn_range);
    });
    csm_dyn_atlas.layout = Layout::eTransferDstOptimal;
    csm_dyn_atlas.live_guest_address = live_csm->info.guest_address;
    csm_dyn_atlas.active_quad_mask = dyn_quad_mask;
    csm_dyn_atlas.valid_quad_mask = dyn_quad_mask;
    return true;
}

void Runtime::SetCsmDynamicRedirect(bool enable) {
    if (enable) {
        csm_dyn_atlas.redirect_active.store(
            bool(csm_dyn_atlas.image) && bool(csm_dyn_atlas.view) &&
                (csm_dyn_atlas.active_quad_mask != 0u),
            std::memory_order_release);
        return;
    }
    csm_dyn_atlas.redirect_active.store(false, std::memory_order_release);
    if (!csm_dyn_atlas.image || csm_dyn_atlas.draw_count == 0u ||
        csm_dyn_atlas.layout == Layout::eShaderReadOnlyOptimal) {
        if (csm_dyn_atlas.draw_count > 0u && csm_dyn_atlas.layout == Layout::eShaderReadOnlyOptimal) {
            csm_dyn_atlas.sampled_ready = true;
        }
        return;
    }
    BeforeImageAccess();
    scheduler.EndRendering();
    const vk::Image dyn_img = csm_dyn_atlas.image;
    const Layout prev_layout = csm_dyn_atlas.layout;
    const vk::ImageSubresourceRange dyn_range{csm_dyn_atlas.aspect_mask, 0u, 1u, 0u, 1u};
    scheduler.Record([dyn_img, prev_layout, dyn_range](vk::CommandBuffer cmdbuf) {
        const vk::PipelineStageFlags2 src_stage =
            (prev_layout == Layout::eDepthAttachmentOptimal)
                ? (Stage::eEarlyFragmentTests | Stage::eLateFragmentTests)
                : Stage::eClear;
        const vk::AccessFlags2 src_access =
            (prev_layout == Layout::eDepthAttachmentOptimal)
                ? AccessBit::eDepthStencilAttachmentWrite
                : AccessBit::eTransferWrite;
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = Stage::eFragmentShader,
            .dstAccessMask = AccessBit::eShaderSampledRead,
            .oldLayout = prev_layout,
            .newLayout = Layout::eShaderReadOnlyOptimal,
            .image = dyn_img,
            .subresourceRange = dyn_range,
        };
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &barrier,
        });
    });
    csm_dyn_atlas.layout = Layout::eShaderReadOnlyOptimal;
    csm_dyn_atlas.sampled_ready = true;
}

void Runtime::TransitCsmDynamicForWrite() {
    if (!csm_dyn_atlas.image || csm_dyn_atlas.layout == Layout::eDepthAttachmentOptimal) {
        return;
    }
    BeforeImageAccess();
    scheduler.EndRendering();
    const vk::Image dyn_img = csm_dyn_atlas.image;
    const Layout prev_layout = csm_dyn_atlas.layout;
    const vk::ImageSubresourceRange dyn_range{csm_dyn_atlas.aspect_mask, 0u, 1u, 0u, 1u};
    scheduler.Record([dyn_img, prev_layout, dyn_range](vk::CommandBuffer cmdbuf) {
        vk::PipelineStageFlags2 src_stage = Stage::eNone;
        vk::AccessFlags2 src_access = AccessBit::eNone;
        if (prev_layout == Layout::eTransferDstOptimal) {
            src_stage = Stage::eClear;
            src_access = AccessBit::eTransferWrite;
        } else if (prev_layout == Layout::eShaderReadOnlyOptimal) {
            src_stage = Stage::eFragmentShader;
            src_access = AccessBit::eShaderSampledRead;
        }
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = Stage::eEarlyFragmentTests | Stage::eLateFragmentTests,
            .dstAccessMask = AccessBit::eDepthStencilAttachmentRead |
                             AccessBit::eDepthStencilAttachmentWrite,
            .oldLayout = prev_layout,
            .newLayout = Layout::eDepthAttachmentOptimal,
            .image = dyn_img,
            .subresourceRange = dyn_range,
        };
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &barrier,
        });
    });
    csm_dyn_atlas.layout = Layout::eDepthAttachmentOptimal;
    csm_dyn_atlas.sampled_ready = false;
}

vk::Pipeline Runtime::GetCsmDynamicOverlayPipeline(vk::PipelineLayout layout,
                                                   vk::Format color_format,
                                                   vk::Format depth_format,
                                                   vk::Format stencil_format) {
    if (!layout || color_format == vk::Format::eUndefined) {
        return {};
    }
    for (u32 i = 0; i < csm_dyn_atlas.overlay_pipe_count; ++i) {
        const auto& e = csm_dyn_atlas.overlay_pipes[i];
        if (e.layout == layout && e.color_format == color_format &&
            e.depth_format == depth_format && e.stencil_format == stencil_format) {
            return e.pipeline;
        }
    }
    const vk::Device dev = instance.GetDevice();
    if (!csm_dyn_atlas.overlay_vs) {
        const vk::ShaderModuleCreateInfo vs_ci{
            .codeSize = sizeof(CSM_DYN_OVERLAY_VERT),
            .pCode = CSM_DYN_OVERLAY_VERT,
        };
        if (dev.createShaderModule(&vs_ci, nullptr, &csm_dyn_atlas.overlay_vs) !=
            vk::Result::eSuccess) {
            return {};
        }
    }
    if (!csm_dyn_atlas.overlay_fs) {
        const vk::ShaderModuleCreateInfo fs_ci{
            .codeSize = sizeof(CSM_DYN_OVERLAY_FRAG),
            .pCode = CSM_DYN_OVERLAY_FRAG,
        };
        if (dev.createShaderModule(&fs_ci, nullptr, &csm_dyn_atlas.overlay_fs) !=
            vk::Result::eSuccess) {
            return {};
        }
    }

    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex,
         .module = csm_dyn_atlas.overlay_vs,
         .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment,
         .module = csm_dyn_atlas.overlay_fs,
         .pName = "main"},
    }};
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport_state{};
    const vk::PipelineRasterizationStateCreateInfo rasterizer{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo multisampling{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineDepthStencilStateCreateInfo depth_stencil{
        .depthTestEnable = VK_FALSE,
        .depthWriteEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };
    const vk::PipelineColorBlendAttachmentState blend_att{
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = vk::BlendFactor::eZero,
        .dstColorBlendFactor = vk::BlendFactor::eOne,
        .colorBlendOp = vk::BlendOp::eAdd,
        .srcAlphaBlendFactor = vk::BlendFactor::eOne,
        .dstAlphaBlendFactor = vk::BlendFactor::eOne,
        .alphaBlendOp = vk::BlendOp::eMin,
        .colorWriteMask = vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo color_blend{
        .attachmentCount = 1u,
        .pAttachments = &blend_att,
    };
    static constexpr std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewportWithCount,
        vk::DynamicState::eScissorWithCount,
    };
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rendering_ci{
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_format,
        .depthAttachmentFormat = depth_format,
        .stencilAttachmentFormat = stencil_format,
    };
    const vk::GraphicsPipelineCreateInfo pci{
        .pNext = &rendering_ci,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisampling,
        .pDepthStencilState = &depth_stencil,
        .pColorBlendState = &color_blend,
        .pDynamicState = &dynamic_info,
        .layout = layout,
    };
    vk::Pipeline created{};
    if (dev.createGraphicsPipelines({}, 1u, &pci, nullptr, &created) != vk::Result::eSuccess ||
        !created) {
        return {};
    }
    if (csm_dyn_atlas.overlay_pipe_count < csm_dyn_atlas.overlay_pipes.size()) {
        csm_dyn_atlas.overlay_pipes[csm_dyn_atlas.overlay_pipe_count++] = {
            layout, color_format, depth_format, stencil_format, created,
        };
    } else {
        dev.destroyPipeline(csm_dyn_atlas.overlay_pipes[0].pipeline);
        csm_dyn_atlas.overlay_pipes[0] = {
            layout, color_format, depth_format, stencil_format, created,
        };
    }
    return created;
}

vk::Pipeline Runtime::GetCsmNormalShadowPipeline(vk::Format color_format,
                                                 vk::Format depth_format,
                                                 vk::Format stencil_format,
                                                 vk::PipelineLayout& out_layout) {
    out_layout = vk::PipelineLayout{};
    if (color_format == vk::Format::eUndefined) {
        return {};
    }
    const vk::Device dev = instance.GetDevice();
    if (!csm_dyn_atlas.normal_dsl) {
        static constexpr std::array<vk::DescriptorSetLayoutBinding, 9> bindings{{
            {.binding = 0u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 2u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 3u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 4u,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 5u,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 6u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 7u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 8u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1u,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};
        const vk::DescriptorSetLayoutCreateInfo dsl_ci{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        if (dev.createDescriptorSetLayout(&dsl_ci, nullptr, &csm_dyn_atlas.normal_dsl) !=
            vk::Result::eSuccess) {
            return {};
        }
    }
    if (!csm_dyn_atlas.normal_layout) {
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0u,
            .size = sizeof(Shader::PushData),
        };
        const vk::PipelineLayoutCreateInfo pl_ci{
            .setLayoutCount = 1u,
            .pSetLayouts = &csm_dyn_atlas.normal_dsl,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pc_range,
        };
        if (dev.createPipelineLayout(&pl_ci, nullptr, &csm_dyn_atlas.normal_layout) !=
            vk::Result::eSuccess) {
            return {};
        }
    }
    out_layout = csm_dyn_atlas.normal_layout;
    for (u32 i = 0; i < csm_dyn_atlas.normal_pipe_count; ++i) {
        const auto& e = csm_dyn_atlas.normal_pipes[i];
        if (e.color_format == color_format && e.depth_format == depth_format &&
            e.stencil_format == stencil_format) {
            return e.pipeline;
        }
    }
    if (!csm_dyn_atlas.overlay_vs) {
        const vk::ShaderModuleCreateInfo vs_ci{
            .codeSize = sizeof(CSM_DYN_OVERLAY_VERT),
            .pCode = CSM_DYN_OVERLAY_VERT,
        };
        if (dev.createShaderModule(&vs_ci, nullptr, &csm_dyn_atlas.overlay_vs) !=
            vk::Result::eSuccess) {
            return {};
        }
    }
    if (!csm_dyn_atlas.normal_fs) {
        const vk::ShaderModuleCreateInfo fs_ci{
            .codeSize = sizeof(CSM_NORMAL_SHADOW_FRAG),
            .pCode = CSM_NORMAL_SHADOW_FRAG,
        };
        if (dev.createShaderModule(&fs_ci, nullptr, &csm_dyn_atlas.normal_fs) !=
            vk::Result::eSuccess) {
            return {};
        }
    }

    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex,
         .module = csm_dyn_atlas.overlay_vs,
         .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment,
         .module = csm_dyn_atlas.normal_fs,
         .pName = "main"},
    }};
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport_state{};
    const vk::PipelineRasterizationStateCreateInfo rasterizer{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo multisampling{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineDepthStencilStateCreateInfo depth_stencil{
        .depthTestEnable = VK_FALSE,
        .depthWriteEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };
    const vk::PipelineColorBlendAttachmentState blend_att{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo color_blend{
        .attachmentCount = 1u,
        .pAttachments = &blend_att,
    };
    static constexpr std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewportWithCount,
        vk::DynamicState::eScissorWithCount,
    };
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rendering_ci{
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_format,
        .depthAttachmentFormat = depth_format,
        .stencilAttachmentFormat = stencil_format,
    };
    const vk::GraphicsPipelineCreateInfo pci{
        .pNext = &rendering_ci,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_state,
        .pRasterizationState = &rasterizer,
        .pMultisampleState = &multisampling,
        .pDepthStencilState = &depth_stencil,
        .pColorBlendState = &color_blend,
        .pDynamicState = &dynamic_info,
        .layout = csm_dyn_atlas.normal_layout,
    };
    vk::Pipeline created{};
    if (dev.createGraphicsPipelines({}, 1u, &pci, nullptr, &created) != vk::Result::eSuccess ||
        !created) {
        return {};
    }
    if (csm_dyn_atlas.normal_pipe_count < csm_dyn_atlas.normal_pipes.size()) {
        csm_dyn_atlas.normal_pipes[csm_dyn_atlas.normal_pipe_count++] = {
            csm_dyn_atlas.normal_layout, color_format, depth_format, stencil_format, created,
        };
    } else {
        dev.destroyPipeline(csm_dyn_atlas.normal_pipes[0].pipeline);
        csm_dyn_atlas.normal_pipes[0] = {
            csm_dyn_atlas.normal_layout, color_format, depth_format, stencil_format, created,
        };
    }
    return created;
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    BeforeImageAccess();
    auto& backing = image->backing;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    const auto& info = image->info;
    ASSERT_MSG(!info.props.is_depth, "only color images change sample counts");
    VideoCore::Image::BackingImage* target;
    const auto it = std::ranges::find(image->backing_images, num_samples,
                                      &VideoCore::Image::BackingImage::num_samples);
    if (it != image->backing_images.end()) {
        target = std::addressof(*it);
    } else {
        auto create_info = backing->image.image_ci;
        create_info.samples = GcnToVk::NumSamples(num_samples, image->supported_samples);
        target = &image->backing_images.emplace_back();
        target->num_samples = num_samples;
        target->image = VideoCore::HostImage{instance.GetDevice(), instance.GetAllocator()};
        target->image.Create(create_info);
        SetObjectName(instance.GetDevice(), target->image.image,
                      "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                      info.size.width, info.size.height, info.size.depth,
                      Gcn::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                      info.guest_address, info.guest_size, info.resources.layers,
                      info.resources.levels, num_samples);
    }

    if (copy_backing) {
        scheduler.EndRendering();
        ASSERT(info.resources.levels == 1 && info.resources.layers == 1);
        Transit(image, Layout::eShaderReadOnlyOptimal, Stage::eFragmentShader,
                AccessBit::eShaderRead);
        // The new backing's old contents do not matter.
        constexpr auto Stages = Stage::eColorAttachmentOutput;
        constexpr auto Accesses = AccessBit::eColorAttachmentRead | AccessBit::eColorAttachmentWrite;
        constexpr auto TargetLayout = Layout::eColorAttachmentOptimal;
        image_barriers.push_back({
            .srcStageMask = Stage::eAllCommands,
            .srcAccessMask = AccessBit::eMemoryRead | AccessBit::eMemoryWrite,
            .dstStageMask = Stages,
            .dstAccessMask = Accesses,
            .oldLayout = Layout::eUndefined,
            .newLayout = TargetLayout,
            .image = target->image,
            .subresourceRange = {image->aspect_mask, 0, 1, 0, info.resources.layers},
        });
        FlushBarriers();
        blitter->CopyMsImage(info.size.width, info.size.height, target->num_samples,
                             info.pixel_format, backing->num_samples > 1, backing->image,
                             target->image);
        target->state.layout = TargetLayout;
        target->state.access_mask = Accesses;
        target->state.pl_stage = Stages;
    }
    backing = target;
}

} // namespace Vulkan

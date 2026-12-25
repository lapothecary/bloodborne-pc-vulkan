// SPDX-License-Identifier: GPL-2.0-or-later
#include "upscale/vk_scene_resolution.h"
#include "vulkan/instance.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/gcn_to_vk.h"
#include "vulkan/shader_module.h"
#include "textures/texture_cache.h"
#include "bbgpu/shaders/depth_resample_frag.h"
#include "bbgpu/shaders/depth_stencil_resample_frag.h"
#include "bbgpu/shaders/depth_stencil_bits_frag.h"
#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbport_toggles.h"
#include <cstdio>
#include <cstdlib>

namespace Vulkan {
SceneTargets::SceneTargets(const Instance& i, Scheduler& s, Runtime& r,
                           VideoCore::TextureCache& t)
    : SceneTargets(i, s, r, [&t](VideoCore::ImageId id, u64 uid) {
        return t.TryGetImage(id, uid);
    }) {}
SceneTargets::SceneTargets(const Instance& i, Scheduler& s, Runtime& r, Lookup get)
    : instance{i}, scheduler{s}, runtime{r}, lookup{std::move(get)} {
    runtime.scene_targets = this;
    const char* force = std::getenv("BB_SCENE_STENCIL_BITS");
    force_stencil_bits = force && force[0] == '1';
    CreateResampleResources();
    atomic_size_packed.store(PackMtSize(size), std::memory_order_relaxed);
    atomic_base_packed.store(PackMtSize(base_size), std::memory_order_relaxed);
}
SceneTargets::~SceneTargets() {
    scheduler.Finish();
    runtime.scene_targets = nullptr;
}
vk::FormatFeatureFlags SceneTargets::Features(vk::Format format) const {
    // Called for every attachment of every draw: the driver query was ~5% of the GPU thread.
    // Core formats index a flat table; extension formats (large enum values) use the map.
    const auto index = u32(format);
    if (index < format_table.size() && format_known[index].load(std::memory_order_acquire)) {
        return format_table[index];
    }
    std::scoped_lock lk{features_mutex};
    if (index < format_table.size()) {
        if (format_known[index].load(std::memory_order_relaxed)) {
            return format_table[index];
        }
    } else if (const auto it = format_features.find(format); it != format_features.end()) {
        return it->second;
    }
    const auto features =
        instance.GetPhysicalDevice().getFormatProperties(format).optimalTilingFeatures;
    if (index < format_table.size()) {
        format_table[index] = features;
        format_known[index].store(true, std::memory_order_release);
    } else {
        format_features.emplace(format, features);
    }
    return features;
}
bool SceneTargets::Blittable(vk::Format format) const {
    const auto features = Features(format);
    const auto required = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst;
    return (features & required) == required;
}
bool SceneTargets::ShaderResampled(const VideoCore::Image& image) const {
    const auto format = image.backing->image.image_ci.format;
    if (!image.info.props.is_depth || (Blittable(format) && !force_stencil_bits)) return false;
    const auto features = Features(format);
    const auto required = vk::FormatFeatureFlagBits::eSampledImage |
                          vk::FormatFeatureFlagBits::eDepthStencilAttachment;
    // Without shader stencil export (e.g. Pascal) depth/stencil stays native: the eight-draw
    // stencil resampler costs too much on such GPUs. BB_SCENE_STENCIL_BITS=1 forces it (tests).
    return (features & required) == required &&
           (!(image.aspect_mask & vk::ImageAspectFlagBits::eStencil) ||
            instance.IsShaderStencilExportSupported() || force_stencil_bits);
}
// 1 for the scene size, 2 for half resolution (the game's post-processing chain), else 0.
// Half resolution needs a scene size that halves exactly: the proxy keeps the scene's factor,
// so the shaders' FragCoord conversion (1920 / scene width) stays correct for it.
static u32 SizeDivisor(const VideoCore::ImageInfo& i, SceneResolution::Size scene,
                       SceneResolution::Size base) {
    if (SceneTargets::MatchesGnmSceneDim(i.size.width, i.size.height, base.width, base.height)) {
        return 1;
    }
    if (SceneTargets::MatchesGnmSceneDim(i.size.width, i.size.height, base.width / 2,
                                         base.height / 2) &&
        scene.width % 2 == 0 && scene.height % 2 == 0 &&
        !BbToggle::Disabled(BbToggle::SceneHalfRes)) {
        return 2;
    }
    return 0;
}
bool SceneTargets::Eligible(const VideoCore::Image& image) const {
    const auto& i = image.info;
    const u32 div = SizeDivisor(i, size, base_size);
    if (!div || i.size.depth != 1 || i.resources.layers != 1 || i.num_samples != 1 ||
        i.props.is_block || !image.backing || image.backing->num_samples != 1) {
        return false;
    }
    if (i.resources.levels != 1) {
        // Mip chains (the bloom pyramid at half resolution): one blitted proxy per level.
        return div == 2 && i.resources.levels <= 16 && !i.props.is_depth &&
               Blittable(image.backing->image.image_ci.format);
    }
    return Blittable(image.backing->image.image_ci.format) || ShaderResampled(image);
}
bool SceneTargets::EligibleScene(const VideoCore::Image& image) const {
    return MatchesGnmSceneDim(image.info.size.width, image.info.size.height, base_size.width,
                              base_size.height) &&
           Eligible(image);
}
SceneResolution::Size SceneTargets::ProxySize(const VideoCore::Image& image, u32 level) const {
    const u32 div = std::max(1u, SizeDivisor(image.info, size, base_size));
    return {std::max(1u, size.width / div >> level), std::max(1u, size.height / div >> level)};
}
bool SceneTargets::EligibleInfoMt(const VideoCore::ImageInfo& i, u32 backing_samples,
                                  vk::Format backing_fmt,
                                  vk::ImageAspectFlags aspect_mask) const noexcept {
    const auto cur_size = SizeMt();
    const auto cur_base = BaseSizeMt();
    const u32 div = SizeDivisor(i, cur_size, cur_base);
    if (!div || i.size.depth != 1 || i.resources.layers != 1 || i.num_samples != 1 ||
        i.props.is_block || backing_samples != 1 || backing_fmt == vk::Format::eUndefined) {
        return false;
    }
    if (i.resources.levels != 1) {
        return div == 2 && i.resources.levels <= 16 && !i.props.is_depth && Blittable(backing_fmt);
    }
    if (Blittable(backing_fmt)) {
        return true;
    }
    if (!i.props.is_depth) {
        return false;
    }
    const auto features = Features(backing_fmt);
    const auto required = vk::FormatFeatureFlagBits::eSampledImage |
                          vk::FormatFeatureFlagBits::eDepthStencilAttachment;
    return (features & required) == required &&
           (!(aspect_mask & vk::ImageAspectFlagBits::eStencil) ||
            instance.IsShaderStencilExportSupported() || force_stencil_bits);
}
bool SceneTargets::EligibleSceneInfoMt(const VideoCore::ImageInfo& i, u32 backing_samples,
                                       vk::Format backing_fmt,
                                       vk::ImageAspectFlags aspect_mask) const noexcept {
    const auto cur_base = BaseSizeMt();
    return MatchesGnmSceneDim(i.size.width, i.size.height, cur_base.width, cur_base.height) &&
           EligibleInfoMt(i, backing_samples, backing_fmt, aspect_mask);
}
SceneResolution::Size SceneTargets::ProxySizeInfoMt(const VideoCore::ImageInfo& i,
                                                    u32 level) const noexcept {
    const auto cur_size = SizeMt();
    const auto cur_base = BaseSizeMt();
    const u32 div = std::max(1u, SizeDivisor(i, cur_size, cur_base));
    return {std::max(1u, cur_size.width / div >> level),
            std::max(1u, cur_size.height / div >> level)};
}
bool SceneTargets::SetSize(SceneResolution::Size next) {
    if (next == size) return false;
    ResolveAll();
    scheduler.Finish();
    for (const auto& [key, entry] : entries) {
        if (auto* image = lookup(entry->source, entry->uid)) {
            image->scene_proxy = false;
        }
    }
    entries.clear(); // no command buffer can still reference these images/views
    tracked.clear();
    ++generation;
    recent = {};
    size = next;
    atomic_size_packed.store(PackMtSize(next), std::memory_order_release);
    std::printf("Scene resolution: raster %ux%u, half-resolution targets %ux%u, UI 1920x1080 "
                "(live)\n", size.width, size.height, size.width / 2, size.height / 2);
    return true;
}
void SceneTargets::ResolveAll() {
    for (auto& [key, entry] : entries) {
        if (entry->state.dirty) {
            if (auto* image = lookup(entry->source, entry->uid)) Copy(*entry, *image, true);
        }
    }
}
void SceneTargets::CleanupStaleEntries() {
    // Remove proxy entries whose native image no longer exists in the texture cache.
    // Called periodically to prevent VRAM leak when textures are evicted during level transitions.
    const size_t entries_before = entries.size();
    std::vector<u64> to_remove;
    for (auto& [key, entry] : entries) {
        // If lookup returns nullptr, the native image was evicted from texture cache
        if (!lookup(entry->source, entry->uid)) {
            to_remove.push_back(key);
        }
    }
    if (!to_remove.empty()) {
        scheduler.Finish(); // no command buffer can reference these views
        for (u64 key : to_remove) {
            if (const auto it = entries.find(key); it != entries.end()) {
                const u64 uid = it->second->uid;
                entries.erase(it);
                // Keep `tracked` clean once no mip levels of `uid` remain in `entries`.
                bool any_left = false;
                for (const auto& [k, e] : entries) {
                    if (e->uid == uid) {
                        any_left = true;
                        break;
                    }
                }
                if (!any_left) {
                    tracked.erase(uid);
                }
            }
        }
        // Clear recent cache since some entries may be deleted
        recent = {};
        std::printf("SceneTargets: cleaned up %zu/%zu stale proxy entries (VRAM leak prevention)\n",
                    to_remove.size(), entries_before);
    }
}
void SceneTargets::NativeAccess(VideoCore::Image& image, vk::AccessFlags2 access,
                                std::source_location caller) {
    if (copying || !image.scene_proxy) return; // most images never had a proxy
    constexpr auto writes = vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
        vk::AccessFlagBits2::eMemoryWrite;
    const u32 levels = std::min(16u, image.info.resources.levels);
    for (u32 level = 0; level < levels; ++level) {
        const auto it = entries.find(Key(image.image_uid, level));
        if (it == entries.end()) continue;
        auto& entry = *it->second;
        if (entry.state.dirty) {
            if (debug) {
                std::printf("Scene native access: %s:%u (%s)\n", caller.file_name(),
                            caller.line(), vk::to_string(access).c_str());
            }
            Copy(entry, image, true);
        }
        if (access & writes) {
            entry.state.NativeWrite();
            if (entry.preserving_partial_ds && access == vk::AccessFlagBits2::eTransferWrite) {
                entry.preserving_partial_ds = false;
            } else {
                entry.pending_partial_ds_aspect = {};
                entry.preserving_partial_ds = false;
            }
        } else if (access) {
            entry.pending_partial_ds_aspect = {};
            entry.preserving_partial_ds = false;
        }
    }
}
bool SceneTargets::TryClearColor(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                                 const vk::ClearColorValue& color) {
    if (copying || !image.scene_proxy || range.base.layer != 0 || range.extent.layers != 1 ||
        ShaderResampled(image) || BbToggle::Disabled(BbToggle::SceneClearProxies)) {
        return false;
    }
    const u32 end_level = range.base.level + range.extent.levels;
    for (u32 level = range.base.level; level < end_level; ++level) {
        if (!entries.contains(Key(image.image_uid, level))) {
            return false;
        }
    }
    for (u32 level = range.base.level; level < end_level; ++level) {
        auto& e = *entries.find(Key(image.image_uid, level))->second;
        Transition(e, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eTransferDstOptimal,
                   vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite);
        scheduler.Record([img = vk::Image(e.image), color](vk::CommandBuffer cmd) {
            cmd.clearColorImage(img, vk::ImageLayout::eTransferDstOptimal, color,
                                vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        });
        e.state.ProxyWrite();
    }
    return true;
}
bool SceneTargets::TryClearDepthStencil(VideoCore::Image& image,
                                        const VideoCore::SubresourceRange& range,
                                        vk::ImageAspectFlags aspect,
                                        const vk::ClearDepthStencilValue& value) {
    if (copying || !image.scene_proxy || range.base.layer != 0 || range.base.level != 0 ||
        range.extent.levels != 1 || range.extent.layers != 1 ||
        BbToggle::Disabled(BbToggle::SceneClearProxies)) {
        return false;
    }
    const auto it = entries.find(Key(image.image_uid, 0));
    if (it == entries.end()) {
        return false;
    }
    const vk::ImageAspectFlags eff_aspect = aspect & image.aspect_mask;
    if (!eff_aspect) {
        return false;
    }
    auto& e = *it->second;
    vk::ImageAspectFlags clear_aspect = eff_aspect;
    vk::ClearDepthStencilValue clear_val = value;
    if (!e.state.valid && eff_aspect != image.aspect_mask) {
        if (eff_aspect & vk::ImageAspectFlagBits::eDepth) {
            e.pending_partial_ds_val.depth = value.depth;
        }
        if (eff_aspect & vk::ImageAspectFlagBits::eStencil) {
            e.pending_partial_ds_val.stencil = value.stencil;
        }
        e.pending_partial_ds_aspect |= eff_aspect;
        if ((e.pending_partial_ds_aspect & image.aspect_mask) != image.aspect_mask) {
            // Only one aspect cleared so far while native still holds the other aspect: let the
            // native clear run so we never lose live stencil/depth if no second clear follows,
            // while preserving `pending_partial_ds_aspect` across that clear's Transit().
            e.preserving_partial_ds = true;
            return false;
        }
        clear_aspect = image.aspect_mask;
        clear_val = e.pending_partial_ds_val;
    }
    e.pending_partial_ds_aspect = {};
    e.preserving_partial_ds = false;
    Transition(e, image.aspect_mask, vk::ImageLayout::eTransferDstOptimal,
               vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite);
    scheduler.Record([img = vk::Image(e.image), clear_val, clear_aspect](vk::CommandBuffer cmd) {
        cmd.clearDepthStencilImage(img, vk::ImageLayout::eTransferDstOptimal, clear_val,
                                   vk::ImageSubresourceRange{clear_aspect, 0, 1, 0, 1});
    });
    e.state.ProxyWrite();
    return true;
}
void SceneTargets::BeginClear(VideoCore::Image& image, const VideoCore::SubresourceRange& range) {
    if (!image.scene_proxy || range.base.layer != 0 || ShaderResampled(image) ||
        BbToggle::Disabled(BbToggle::SceneClearProxies)) {
        return;
    }
    for (u32 level = range.base.level; level < range.base.level + range.extent.levels; ++level) {
        if (const auto it = entries.find(Key(image.image_uid, level)); it != entries.end()) {
            it->second->state.dirty = false; // overwritten next: nothing to resolve
        }
    }
}
void SceneTargets::EndClear(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                            const vk::ClearColorValue& color) {
    if (!image.scene_proxy || range.base.layer != 0 || ShaderResampled(image) ||
        BbToggle::Disabled(BbToggle::SceneClearProxies)) {
        return;
    }
    for (u32 level = range.base.level; level < range.base.level + range.extent.levels; ++level) {
        const auto it = entries.find(Key(image.image_uid, level));
        if (it == entries.end()) {
            continue;
        }
        auto& e = *it->second;
        Transition(e, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eTransferDstOptimal,
                   vk::PipelineStageFlagBits2::eClear, vk::AccessFlagBits2::eTransferWrite);
        scheduler.Record([image = vk::Image(e.image), color](vk::CommandBuffer cmd) {
            cmd.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, color,
                                vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        });
        e.state.CopiedToProxy(); // both hold the clear value
    }
}
void SceneTargets::Transition(Entry& e, vk::ImageAspectFlags aspect, vk::ImageLayout layout,
                               vk::PipelineStageFlags2 stages, vk::AccessFlags2 access) {
    constexpr vk::AccessFlags2 kWriteAccessMask =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderStorageWrite |
        vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
        vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eMemoryWrite;
    const vk::AccessFlags2 dst_writes = access & kWriteAccessMask;
    if (e.layout == layout && !e.write_access && !dst_writes) {
        e.stages |= stages;
        return;
    }
    scheduler.EndRendering();
    const bool from_undef = (e.layout == vk::ImageLayout::eUndefined);
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = from_undef ? vk::PipelineStageFlagBits2::eTopOfPipe : e.stages,
        .srcAccessMask = from_undef ? vk::AccessFlags2{} : e.write_access,
        .dstStageMask = stages, .dstAccessMask = access,
        .oldLayout = e.layout, .newLayout = layout,
        .image = e.image, .subresourceRange = {aspect, 0, 1, 0, 1},
    };
    scheduler.Record([barrier](vk::CommandBuffer cmd) {
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    });
    e.layout = layout;
    e.stages = stages;
    e.write_access = dst_writes;
}
void SceneTargets::Copy(Entry& e, VideoCore::Image& original, bool to_native) {
    copying = true;
    scheduler.EndRendering();
    const Runtime::TransferMark mark{runtime, to_native ? "scene proxy resolve" : "scene proxy fill",
                                     original};
    if (debug) {
        std::printf("Scene %s: %s %ux%u level %u\n", to_native ? "resolve" : "fill",
                    vk::to_string(original.info.pixel_format).c_str(), original.info.size.width,
                    original.info.size.height, e.level);
    }
    const vk::Image src = to_native ? vk::Image(e.image) : original.GetImage();
    const vk::Image dst = to_native ? original.GetImage() : vk::Image(e.image);
    if (ShaderResampled(original)) {
        constexpr auto read_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        constexpr auto write_layout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
        constexpr auto read_stage = vk::PipelineStageFlagBits2::eFragmentShader;
        constexpr auto write_stage = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                     vk::PipelineStageFlagBits2::eLateFragmentTests;
        constexpr auto read_access = vk::AccessFlagBits2::eShaderSampledRead;
        constexpr auto write_access = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                      vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        runtime.Transit(&original, to_native ? write_layout : read_layout,
                        to_native ? write_stage : read_stage,
                        to_native ? write_access : read_access);
        runtime.FlushBarriers();
        Transition(e, original.aspect_mask, to_native ? read_layout : write_layout,
                   to_native ? read_stage : write_stage, to_native ? read_access : write_access);
        const auto& proxy = e.image.image_ci.extent;
        Resample(e, src, dst, original,
                 to_native ? vk::Extent2D{original.info.size.width, original.info.size.height}
                           : vk::Extent2D{proxy.width, proxy.height});
        // (Depth proxies are single-level: Eligible.)
        if (to_native) e.state.Resolved(); else e.state.CopiedToProxy();
        copying = false;
        return;
    }
    const VideoCore::SubresourceRange level_range{.base = {e.level, 0}, .extent = {1, 1}};
    runtime.Transit(&original, to_native ? vk::ImageLayout::eTransferDstOptimal
                                       : vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits2::eTransfer,
                    to_native ? vk::AccessFlagBits2::eTransferWrite : vk::AccessFlagBits2::eTransferRead,
                    level_range);
    runtime.FlushBarriers();
    Transition(e, original.aspect_mask,
               to_native ? vk::ImageLayout::eTransferSrcOptimal : vk::ImageLayout::eTransferDstOptimal,
               vk::PipelineStageFlagBits2::eTransfer,
               to_native ? vk::AccessFlagBits2::eTransferRead : vk::AccessFlagBits2::eTransferWrite);
    const vk::Offset3D native{s32(std::max(1u, original.info.size.width >> e.level)),
                              s32(std::max(1u, original.info.size.height >> e.level)), 1};
    const vk::Offset3D reduced{s32(e.image.image_ci.extent.width),
                               s32(e.image.image_ci.extent.height), 1};
    for (auto aspect : {vk::ImageAspectFlagBits::eColor, vk::ImageAspectFlagBits::eDepth,
                        vk::ImageAspectFlagBits::eStencil}) {
        if (!(original.aspect_mask & aspect)) continue;
        const vk::ImageBlit region{
            .srcSubresource = {aspect, to_native ? 0u : e.level, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{}, to_native ? reduced : native},
            .dstSubresource = {aspect, to_native ? e.level : 0u, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{}, to_native ? native : reduced},
        };
        // Nearest preserves depth/stencil and avoids assuming linear blit support for
        // integer G-buffer formats. FSR reconstructs color at the HDR scene boundary.
        scheduler.Record([src,dst,region](vk::CommandBuffer cmd) {
            cmd.blitImage(src, vk::ImageLayout::eTransferSrcOptimal, dst,
                          vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eNearest);
        });
    }
    if (to_native) e.state.Resolved(); else e.state.CopiedToProxy();
    copying = false;
}
void SceneTargets::Resample(Entry& e, vk::Image src, vk::Image dst, const VideoCore::Image& original,
                            vk::Extent2D dst_size) {
    const auto device = instance.GetDevice();
    const auto format = original.backing->image.image_ci.format;
    const bool stencil = bool(original.aspect_mask & vk::ImageAspectFlagBits::eStencil);
    const bool stencil_bits = stencil && !depth_stencil_frag;
    // S6-3: Reuse persistent resample views cached on `Entry` (zero per-call vkCreateImageView
    // / DeferOperation(vkDestroyImageView) churn).
    if (e.resample_src_img != src || e.resample_dst_img != dst || e.resample_fmt != format ||
        !e.resample_depth_view || !e.resample_target_view ||
        (stencil && !e.resample_stencil_view)) [[unlikely]] {
        auto old_d = std::move(e.resample_depth_view);
        auto old_s = std::move(e.resample_stencil_view);
        auto old_t = std::move(e.resample_target_view);
        if (old_d || old_s || old_t) {
            scheduler.DeferOperation(
                [d = std::move(old_d), s = std::move(old_s), t = std::move(old_t)]() mutable {});
        }
        const auto make_view = [&](vk::Image image, vk::ImageAspectFlags aspect,
                                   vk::ImageUsageFlags usage) {
            const vk::ImageViewUsageCreateInfo usage_ci{.usage = usage};
            return Check(device.createImageViewUnique({
                .pNext = &usage_ci, .image = image, .viewType = vk::ImageViewType::e2D,
                .format = format, .subresourceRange = {aspect, 0, 1, 0, 1},
            }));
        };
        e.resample_depth_view =
            make_view(src, vk::ImageAspectFlagBits::eDepth, vk::ImageUsageFlagBits::eSampled);
        e.resample_stencil_view =
            stencil ? make_view(src, vk::ImageAspectFlagBits::eStencil,
                                vk::ImageUsageFlagBits::eSampled)
                    : vk::UniqueImageView{};
        e.resample_target_view = make_view(dst, original.aspect_mask,
                                           vk::ImageUsageFlagBits::eDepthStencilAttachment);
        e.resample_src_img = src;
        e.resample_dst_img = dst;
        e.resample_fmt = format;
    }
    const vk::ImageView depth_view = *e.resample_depth_view;
    const vk::ImageView stencil_view = stencil ? *e.resample_stencil_view : vk::ImageView{};
    const vk::ImageView target_view = *e.resample_target_view;
    const auto pipeline = ResamplePipeline(format, stencil);
    const auto layout = *resample_layout;
    scheduler.RecordCrumb({.name = "scene resample"}, [=](vk::CommandBuffer cmd) {
        const vk::RenderingAttachmentInfo attachment{
            .imageView = target_view,
            .imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        auto stencil_attachment = attachment;
        if (stencil_bits) {
            stencil_attachment.loadOp = vk::AttachmentLoadOp::eClear;
            stencil_attachment.clearValue.depthStencil = vk::ClearDepthStencilValue{0.f, 0};
        }
        cmd.beginRendering({
            .renderArea = {{0, 0}, dst_size}, .layerCount = 1,
            .pDepthAttachment = &attachment,
            .pStencilAttachment = stencil ? &stencil_attachment : nullptr,
        });
        const std::array infos{
            vk::DescriptorImageInfo{{}, depth_view, vk::ImageLayout::eShaderReadOnlyOptimal},
            vk::DescriptorImageInfo{{}, stencil_view, vk::ImageLayout::eShaderReadOnlyOptimal},
        };
        const std::array writes{
            vk::WriteDescriptorSet{.dstBinding = 0, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eSampledImage,
                                   .pImageInfo = &infos[0]},
            vk::WriteDescriptorSet{.dstBinding = 1, .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eSampledImage,
                                   .pImageInfo = &infos[1]},
        };
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0,
                                 vk::ArrayProxy<const vk::WriteDescriptorSet>(
                                     stencil ? 2u : 1u, writes.data()));
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        cmd.setViewportWithCount(vk::Viewport{0.f, 0.f, float(dst_size.width),
                                              float(dst_size.height), 0.f, 1.f});
        cmd.setScissorWithCount(vk::Rect2D{{0, 0}, dst_size});
        if (DynCheck::Enabled()) {
            DynCheck::Set(cmd, {vk::Rect2D{{0, 0}, dst_size}}, "scene resample");
            DynCheck::SetViewports(cmd, {vk::Viewport{0.f, 0.f, float(dst_size.width), float(dst_size.height), 0.f, 1.f}}, "scene resample");
        }
        if (stencil_bits) {
            // Copy depth first, then reconstruct all eight stencil bits without needing
            // VK_EXT_shader_stencil_export (e.g. Pascal). Discard keeps unset bits clear.
            for (u32 bit : {0u, 1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u}) {
                cmd.pushConstants(layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(bit), &bit);
                cmd.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, bit);
                cmd.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, bit);
                cmd.draw(3, 1, 0, 0);
            }
        } else {
            cmd.draw(3, 1, 0, 0);
        }
        cmd.endRendering();
    });
    // The guest pipelines' dynamic state must be emitted again after this pipeline.
    scheduler.BumpDescriptorStateEpoch();
    scheduler.GetDynamicState().Invalidate();
}
void SceneTargets::CreateResampleResources() {
    const auto device = instance.GetDevice();
    fs_tri_vert = vk::UniqueShaderModule(CompileSPV(FULLSCREEN_VERT, device), device);
    depth_frag = vk::UniqueShaderModule(CompileSPV(DEPTH_RESAMPLE_FRAG, device), device);
    if (instance.IsShaderStencilExportSupported() && !force_stencil_bits) {
        depth_stencil_frag =
            vk::UniqueShaderModule(CompileSPV(DEPTH_STENCIL_RESAMPLE_FRAG, device), device);
    }
    if (!depth_stencil_frag) {
        stencil_bits_frag =
            vk::UniqueShaderModule(CompileSPV(DEPTH_STENCIL_BITS_FRAG, device), device);
    }
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eSampledImage, 1,
                                       vk::ShaderStageFlagBits::eFragment},
        vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eSampledImage, 1,
                                       vk::ShaderStageFlagBits::eFragment},
    };
    resample_set_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(bindings.size()), .pBindings = bindings.data(),
    }));
    const auto set_layout = *resample_set_layout;
    const vk::PushConstantRange push{vk::ShaderStageFlagBits::eFragment, 0, sizeof(u32)};
    resample_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1, .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    }));
}
vk::Pipeline SceneTargets::ResamplePipeline(vk::Format format, bool stencil) {
    const bool stencil_bits = stencil && !depth_stencil_frag;
    const std::pair key{format, stencil};
    for (const auto& [k, pipeline] : resample_pipelines) if (k == key) return *pipeline;
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineMultisampleStateCreateInfo multisampling{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    // Reference, compare and write masks are static; the exported value replaces the reference.
    const vk::StencilOpState stencil_op{
        .failOp = vk::StencilOp::eReplace, .passOp = vk::StencilOp::eReplace,
        .depthFailOp = vk::StencilOp::eReplace, .compareOp = vk::CompareOp::eAlways,
        .compareMask = 0xff, .writeMask = 0xff, .reference = 0,
    };
    const vk::PipelineDepthStencilStateCreateInfo depth_state{
        .depthTestEnable = true, .depthWriteEnable = true,
        .depthCompareOp = vk::CompareOp::eAlways,
        .stencilTestEnable = stencil, .front = stencil_op, .back = stencil_op,
    };
    const std::array dynamic_states{vk::DynamicState::eViewportWithCount,
                                    vk::DynamicState::eScissorWithCount,
                                    vk::DynamicState::eStencilWriteMask,
                                    vk::DynamicState::eStencilReference};
    const vk::PipelineDynamicStateCreateInfo dynamic_info{
        .dynamicStateCount = stencil_bits ? 4u : 2u, .pDynamicStates = dynamic_states.data(),
    };
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex,
                                          .module = *fs_tri_vert, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                                          .module = stencil ? (stencil_bits ? *stencil_bits_frag :
                                                             *depth_stencil_frag) : *depth_frag,
                                          .pName = "main"},
    };
    const vk::PipelineRenderingCreateInfo rendering{
        .depthAttachmentFormat = format,
        .stencilAttachmentFormat = stencil ? format : vk::Format::eUndefined,
    };
    const vk::PipelineColorBlendStateCreateInfo color_blending{};
    const vk::PipelineViewportStateCreateInfo viewport_info{};
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1.f};
    auto pipeline = Check(instance.GetDevice().createGraphicsPipelineUnique(VK_NULL_HANDLE, {
        .pNext = &rendering, .stageCount = u32(stages.size()), .pStages = stages.data(),
        .pVertexInputState = &vertex_input, .pInputAssemblyState = &input_assembly,
        .pViewportState = &viewport_info, .pRasterizationState = &raster,
        .pMultisampleState = &multisampling, .pDepthStencilState = &depth_state,
        .pColorBlendState = &color_blending, .pDynamicState = &dynamic_info,
        .layout = *resample_layout,
    }));
    const auto result = *pipeline;
    resample_pipelines.emplace_back(key, std::move(pipeline));
    return result;
}
SceneTargets::Entry& SceneTargets::Get(VideoCore::ImageId id, u32 level, bool discard_contents) {
    auto& original = *lookup(id, 0);
    const u64 key = Key(original.image_uid, level);
    // A draw has up to six targets, mostly the same as the previous draw's.
    for (const auto& [recent_key, recent_entry] : recent) {
        if (recent_entry && recent_key == key) {
            if (!discard_contents && !recent_entry->state.valid) {
                Copy(*recent_entry, original, false);
            }
            return *recent_entry;
        }
    }
    auto& entry = entries[key];
    original.scene_proxy = true;
    if (!entry) {
        entry = std::make_unique<Entry>();
        entry->source = id;
        entry->uid = original.image_uid;
        entry->level = level;
        entry->image = VideoCore::HostImage(instance.GetDevice(), instance.GetAllocator());
        auto ci = original.backing->image.image_ci;
        ci.pNext = nullptr;
        const auto proxy = ProxySize(original, level);
        ci.extent = vk::Extent3D{proxy.width, proxy.height, 1};
        ci.mipLevels = 1;
        entry->image.Create(ci);
        tracked.insert(original.image_uid);
    }
    recent[recent_next++ % recent.size()] = {key, entry.get()};
    if (!discard_contents && !entry->state.valid) {
        Copy(*entry, original, false);
    }
    return *entry;
}
vk::ImageView SceneTargets::View(Entry& e, const VideoCore::Image& original,
                                 const VideoCore::ImageViewInfo& info) {
    for (const auto& [key,view] : e.views) if (key == info) return *view;
    vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor;
    if (original.info.props.is_depth) {
        if (info.is_storage) {
            aspect = original.aspect_mask;
        } else if ((original.aspect_mask & vk::ImageAspectFlagBits::eStencil) &&
                   GcnToVk::IsFormatStencilCompatible(info.format)) {
            aspect = vk::ImageAspectFlagBits::eStencil;
        } else {
            aspect = vk::ImageAspectFlagBits::eDepth;
        }
    }
    const auto format = original.info.props.is_depth ? original.backing->image.image_ci.format : info.format;
    vk::ImageViewUsageCreateInfo view_usage{.usage = e.image.image_ci.usage};
    const auto fmt_props = instance.GetPhysicalDevice().getFormatProperties(format);
    if (!(fmt_props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage)) {
        view_usage.usage &= ~vk::ImageUsageFlagBits::eStorage;
    }
    auto view = Check(instance.GetDevice().createImageViewUnique({
        .pNext = &view_usage,
        .image = e.image, .viewType = vk::ImageViewType::e2D, .format = format,
        .components = info.mapping, .subresourceRange = {aspect,0,1,0,1},
    }));
    const auto result = *view;
    e.views.emplace_back(info, std::move(view));
    return result;
}
SceneTargets::Target SceneTargets::Attachment(VideoCore::ImageId id,
                                              const VideoCore::ImageViewInfo& info,
                                              bool discard_contents, bool readonly_depth) {
    auto& original = *lookup(id, 0);
    auto& e = Get(id, info.range.base.level, discard_contents);
    const bool depth = original.info.props.is_depth;
    if (depth && readonly_depth) {
        constexpr auto layout = vk::ImageLayout::eDepthStencilReadOnlyOptimal;
        if (e.layout != layout) {
            Transition(e, original.aspect_mask, layout,
                       vk::PipelineStageFlagBits2::eAllGraphics |
                           vk::PipelineStageFlagBits2::eComputeShader,
                       vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                           vk::AccessFlagBits2::eShaderSampledRead);
        }
        auto attachment_info = info;
        attachment_info.is_storage = true; // include stencil in attachment views
        return {e.image, View(e, original, attachment_info), e.layout, e.image.image_ci.usage};
    }
    const auto layout = depth ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                              : vk::ImageLayout::eColorAttachmentOptimal;
    // Consecutive draws can stay in the same render pass.
    if (e.layout != layout) {
        Transition(e, original.aspect_mask, layout,
            depth ? vk::PipelineStageFlagBits2::eEarlyFragmentTests | vk::PipelineStageFlagBits2::eLateFragmentTests
                  : vk::PipelineStageFlags2(vk::PipelineStageFlagBits2::eColorAttachmentOutput),
            depth ? vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eDepthStencilAttachmentWrite
                  : vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite);
    }
    e.state.ProxyWrite();
    auto attachment_info = info;
    attachment_info.is_storage = true; // include stencil in attachment views
    return {e.image, View(e, original, attachment_info), e.layout, e.image.image_ci.usage};
}
vk::ImageView SceneTargets::DepthSampledView(VideoCore::ImageId id,
                                             const VideoCore::ImageViewInfo& info) {
    auto* original = lookup(id, 0);
    if (!original || !original->info.props.is_depth) {
        return {};
    }
    const auto it = entries.find(Key(original->image_uid, info.range.base.level));
    if (it == entries.end() || !it->second) {
        return {};
    }
    VideoCore::ImageViewInfo depth_vi{};
    depth_vi.type = Gcn::ImageType::Color2D;
    depth_vi.format = vk::Format::eD32Sfloat;
    depth_vi.range = info.range;
    depth_vi.range.extent.levels = 1u;
    depth_vi.range.extent.layers = 1u;
    depth_vi.is_storage = false;
    return View(*it->second, *original, depth_vi);
}
SceneTargets::Target SceneTargets::StorageWrite(VideoCore::ImageId id,
                                                const VideoCore::ImageViewInfo& info,
                                                vk::PipelineStageFlags2 stages,
                                                vk::AccessFlags2 access) {
    auto& original = *lookup(id, 0);
    auto& e = Get(id, info.range.base.level, /*discard_contents=*/true);
    Transition(e, original.aspect_mask, vk::ImageLayout::eGeneral, stages, access);
    e.state.ProxyWrite();
    return {e.image, View(e, original, info), e.layout, e.image.image_ci.usage};
}
bool SceneTargets::CopyProxy(VideoCore::ImageId src_id, u32 src_level, VideoCore::ImageId dst_id,
                             u32 dst_level) {
    auto* src_orig = lookup(src_id, 0);
    auto* dst_orig = lookup(dst_id, 0);
    if (!src_orig || !dst_orig || !ProxyCurrent(*src_orig, src_level, 1u) || !Eligible(*dst_orig)) {
        return false;
    }
    const auto src_it = entries.find(Key(src_orig->image_uid, src_level));
    if (src_it == entries.end()) {
        return false;
    }
    auto& src_e = *src_it->second;
    auto& dst_e = Get(dst_id, dst_level, /*discard_contents=*/true);
    const auto s_ext = src_e.image.image_ci.extent;
    const auto d_ext = dst_e.image.image_ci.extent;
    if (s_ext.width != d_ext.width || s_ext.height != d_ext.height) {
        return false;
    }
    Transition(src_e, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eTransferSrcOptimal,
               vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    Transition(dst_e, vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eTransferDstOptimal,
               vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    const vk::ImageCopy region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
        .srcOffset = {0, 0, 0},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
        .dstOffset = {0, 0, 0},
        .extent = {s_ext.width, s_ext.height, 1u},
    };
    scheduler.Record([src = vk::Image(src_e.image), dst = vk::Image(dst_e.image),
                      region](vk::CommandBuffer cmd) {
        cmd.copyImage(src, vk::ImageLayout::eTransferSrcOptimal, dst,
                      vk::ImageLayout::eTransferDstOptimal, region);
    });
    dst_e.state.ProxyWrite();
    return true;
}
bool SceneTargets::ProxyCurrent(const VideoCore::Image& image, u32 level, u32 levels) const {
    if (copying || !image.scene_proxy || levels != 1) {
        return false;
    }
    const auto it = entries.find(Key(image.image_uid, level));
    return it != entries.end() && it->second->state.valid;
}
bool SceneTargets::OwnsView(u64 image_uid, vk::ImageView view, u32 level) const {
    if (!view || !tracked.contains(image_uid)) {
        return false;
    }
    const auto it = entries.find(Key(image_uid, level));
    if (it == entries.end()) {
        return false;
    }
    for (const auto& [key, v] : it->second->views) {
        if (*v == view) {
            return true;
        }
    }
    return false;
}
vk::ImageLayout SceneTargets::PrepareSample(const VideoCore::Image& image, u32 level) {
    const auto it = entries.find(Key(image.image_uid, level));
    if (it == entries.end()) {
        return image.info.props.is_depth ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                         : vk::ImageLayout::eShaderReadOnlyOptimal;
    }
    auto& e = *it->second;
    if (image.info.props.is_depth) {
        constexpr auto layout = vk::ImageLayout::eDepthStencilReadOnlyOptimal;
        if (e.layout != layout) {
            Transition(e, image.aspect_mask, layout,
                       vk::PipelineStageFlagBits2::eAllGraphics |
                           vk::PipelineStageFlagBits2::eComputeShader,
                       vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                           vk::AccessFlagBits2::eShaderSampledRead);
        }
        return layout;
    }
    constexpr auto layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    if (e.layout != layout) {
        Transition(e, image.aspect_mask, layout,
                   vk::PipelineStageFlagBits2::eVertexShader |
                       vk::PipelineStageFlagBits2::eFragmentShader |
                       vk::PipelineStageFlagBits2::eComputeShader,
                   vk::AccessFlagBits2::eShaderSampledRead);
    }
    return layout;
}
std::optional<SceneTargets::Target> SceneTargets::SampleProxy(
    const VideoCore::Image& image, const VideoCore::ImageViewInfo& info) {
    const u32 level = info.range.base.level;
    if (!ProxyCurrent(image, level, info.range.extent.levels)) {
        return std::nullopt;
    }
    const auto it = entries.find(Key(image.image_uid, level));
    if (it == entries.end()) {
        return std::nullopt;
    }
    auto& e = *it->second;
    const auto layout = PrepareSample(image, level);
    return Target{e.image, View(e, image, info), layout, e.image.image_ci.usage};
}
SceneTargets::Target SceneTargets::Read(VideoCore::ImageId id,
                                       const VideoCore::ImageViewInfo& info,
                                       vk::PipelineStageFlags2 stages, vk::AccessFlags2 access) {
    auto& original = *lookup(id, 0);
    auto& e = Get(id);
    Transition(e, original.aspect_mask, vk::ImageLayout::eGeneral, stages, access);
    return {e.image, View(e, original, info), e.layout, e.image.image_ci.usage};
}
} // namespace Vulkan

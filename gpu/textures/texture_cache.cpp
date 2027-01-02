// SPDX-License-Identifier: GPL-2.0-or-later
// The texture cache: construction, lookup, overlap resolution, bindings and samplers.
#include "textures/texture_cache.h"

#include <algorithm>
#include <chrono>

#include <xxhash.h>

#include "bbcoop_api.h"
#include "bbport_button_prompts.h"
#include "bbport_portrait_remaster.h"
#include "bbport_portraits.h"
#include "bbport_settings.h"
#include "common/assert.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "render/gcn_to_vk.h"
#include "textures/direct_textures.h"
#include "textures/format_class.h"
#include "buffers/buffer_cache.h"
#include "vulkan/instance.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "upscale/vk_scene_resolution.h"

namespace VideoCore {

namespace {

/// Submissions an image must have been unused before an overlap may evict it.
constexpr u64 TicksBeforeRemoval = 32;

/// The slot of a FindImage result.
u64 FoundSlot(const ImageInfo& info, TextureCache::BindingType type, bool exact_fmt) {
    u64 key = info.guest_address ^ u64(info.guest_size) << 17 ^ u64(info.pixel_format) << 40 ^
              u64(info.size.width) << 24 ^ info.size.height ^ u64(type) << 58 ^ u64(exact_fmt) << 63;
    key = (key ^ key >> 33) * 0xFF51AFD7ED558CCDull;
    key = (key ^ key >> 33) * 0xC4CEB9FE1A85EC53ull;
    return key ^ key >> 33;
}

} // namespace

void TextureCache::NotePortraitTexture(Image& image) {
    const auto format = image.info.pixel_format;
    if (image.info.size.width != BbPortraits::ModelWidth ||
        image.info.size.height != BbPortraits::ModelHeight ||
        (format != vk::Format::eR8G8B8A8Srgb && format != vk::Format::eB8G8R8A8Srgb) ||
        !True(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    static std::atomic<s64> captured_at{0};
    const s64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 last = captured_at.load(std::memory_order_relaxed);
    if (now - last < 500 || !captured_at.compare_exchange_strong(last, now)) {
        return;
    }
    const u32 width = image.info.size.width;
    const u32 height = image.info.size.height;
    const u32 size = width * height * 4u;
    const bool bgra = format == vk::Format::eB8G8R8A8Srgb;
    const auto download = runtime.GetStagingPool().Request(size, MemoryType::HostCached, 16, true);
    const vk::BufferImageCopy copy = {
        .bufferOffset = download.offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                             .mipLevel = 0,
                             .baseArrayLayer = 0,
                             .layerCount = 1},
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&copy, 1});
    scheduler.DeferPriorityOperation([this, download, size, width, height, bgra] {
        download.Invalidate();
        std::vector<u8> rgba(download.mapped, download.mapped + size);
        if (bgra) {
            for (size_t at = 0; at < rgba.size(); at += 4) {
                std::swap(rgba[at], rgba[at + 2]);
            }
        }
        bbcoop_portrait_model(rgba.data(), int(width), int(height));
        runtime.GetStagingPool().FreeDeferred(download);
    });
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, BbCp::CommandProcessor* command_processor_,
                           BufferCache& buffer_cache_, BbMem::PageWatch& page_watch_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      command_processor{command_processor_}, buffer_cache{buffer_cache_},
      page_watch{page_watch_}, detiler{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()},
      hot_granule_hits{std::make_unique<u8[]>(kHotGranuleCount)} {
    const u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;
    UpdateMemoryBudget();
    last_applied_tq =
        std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3);
    last_applied_sq =
        std::clamp(BbSettings::Get().shadow_quality.load(std::memory_order_relaxed), 0, 4);
    DirectTextures::SetActiveCache(this);
}

TextureCache::~TextureCache() {
    DirectTextures::SetActiveCache(nullptr);
}

u64 TextureCache::CurrentTick() const {
    return scheduler.CurrentTick();
}

std::string TextureCache::DescribeImagesIn(VAddr addr, u64 size) {
    std::unique_lock lock{mutex, std::try_to_lock}; // the caller may hold it already
    if (!lock.owns_lock()) {
        return " [images: not looked up]";
    }
    std::string out;
    int count = 0;
    ForEachImageInRegion(addr, size, [&](ImageId, Image& image) {
        if (count++ < 3) {
            out += fmt::format(" [image {:#x}+{:#x} {}x{} fmt {} tile {}{}{}]",
                               image.info.guest_address, image.info.guest_size,
                               image.info.size.width, image.info.size.height,
                               u32(image.info.pixel_format), u32(image.info.tile_mode),
                               image.usage.render_target ? " RT" : "",
                               True(image.flags & ImageFlagBits::GpuModified) ? " gpu" : "");
        }
    });
    if (count > 3) {
        out += fmt::format(" +{} more", count - 3);
    }
    return out;
}

ImageId TextureCache::InsertImage(const ImageInfo& info) {
    const ImageId id = slot_images.insert(instance, runtime, slot_image_views, info);
    RegisterImage(id);
    if (Image::IsCsmShadowAtlas(info)) {
        Image& img = slot_images[id];
        if (img.backing && img.backing->image.image_ci.extent.width != info.size.width) {
            runtime.ClearDepthStencilImage(&img, SubresourceRange{{0, 0}, info.resources},
                                           vk::ImageAspectFlagBits::eDepth,
                                           vk::ClearDepthStencilValue{1.0f, 0u});
            img.flags &= ~ImageFlagBits::Dirty;
        }
    }
    return id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const ImageInfo& info = desc.info;
    ASSERT(info.guest_address != 0);
    std::scoped_lock lock{mutex};

    const bool is_portrait_target = BbPortraitRemaster::IsRegisteredTargetFast(info.guest_address);

    // A remembered result: an exact match stays valid while that image is registered with the
    // same description, a resolved overlap (a view into another image) until any registration
    // changes.
    FoundImage& found = found_images[FoundSlot(info, desc.type, exact_fmt) % found_images.size()];
    const auto still_exact = [&] {
        if (found.view_mip >= 0 || found.view_slice >= 0 || !found.image_id ||
            !slot_images.is_allocated(found.image_id)) {
            return false;
        }
        const Image& image = slot_images[found.image_id];
        return True(image.flags & ImageFlagBits::Registered) &&
               (found.image_uid == 0 || image.image_uid == found.image_uid) &&
               image.info.guest_address == info.guest_address &&
               image.info.guest_size == info.guest_size && image.info.size == info.size &&
               image.info.pixel_format == info.pixel_format;
    };
    if (!is_portrait_target &&
        (found.generation == registry_generation.load(std::memory_order_relaxed) ||
         still_exact()) &&
        found.address == info.guest_address && found.size == info.guest_size &&
        found.extent == info.size && found.format == info.pixel_format &&
        found.type == info.type && found.exact_fmt == exact_fmt && found.binding == desc.type &&
        found.levels == info.resources.levels && found.layers == info.resources.layers &&
        !BbToggle::Disabled(BbToggle::FindImageCache)) {
        Image& image = slot_images[found.image_id];
        image.tick_accessed_last = CurrentTick();
        TouchImage(image);
        if (found.view_mip > 0) {
            desc.view_info.range.base.level = found.view_mip;
        }
        if (found.view_slice > 0) {
            desc.view_info.range.base.layer = found.view_slice;
        }
        return found.image_id;
    }

    // V3.2: O(1) lookup for pre-uploaded .tpf/.gnf asset textures without walking ImageRegistry pages.
    if (!is_portrait_target)
    if (const auto it = direct_assets_by_addr.find(info.guest_address);
        it != direct_assets_by_addr.end()) {
        if (!slot_images.is_allocated(it->second) ||
            False(slot_images[it->second].flags & ImageFlagBits::DirectImmutable)) {
            direct_assets_by_addr.erase(it);
        } else {
            const ImageId cand_id = it->second;
            Image& cand = slot_images[cand_id];
            const ImageInfo& cached = cand.info;
            if (True(cand.flags & ImageFlagBits::Registered) &&
                cached.guest_address == info.guest_address &&
                cached.guest_size == info.guest_size && cached.size == info.size &&
                cached.resources == info.resources &&
                cached.props.is_depth == info.props.is_depth &&
                IsVulkanFormatCompatible(cached.pixel_format, info.pixel_format) &&
                (cached.type == info.type || info.size == Extent3D{1, 1, 1}) &&
                (!exact_fmt || cached.pixel_format == info.pixel_format)) {
                cand.tick_accessed_last = CurrentTick();
                TouchImage(cand);
                found = FoundImage{
                    .address = info.guest_address,
                    .size = info.guest_size,
                    .extent = info.size,
                    .format = info.pixel_format,
                    .type = info.type,
                    .exact_fmt = exact_fmt,
                    .binding = desc.type,
                    .levels = info.resources.levels,
                    .layers = info.resources.layers,
                    .generation = registry_generation.load(std::memory_order_relaxed),
                    .image_id = cand_id,
                    .image_uid = cand.image_uid,
                    .view_mip = -1,
                    .view_slice = -1,
                };
                return cand_id;
            }
        }
    }

    ImageIds overlapping;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId id, Image&) { overlapping.push_back(id); });

    // An exact match: same place, size and extent, covering resources, a compatible format and the
    // type (but for 1x1x1 images); the last one wins.
    ImageId image_id{};
    for (const ImageId id : overlapping) {
        const Image& cand = slot_images[id];
        const ImageInfo& cached = cand.info;
        if (is_portrait_target && True(cand.flags & ImageFlagBits::DirectImmutable)) {
            continue;
        }
        if (cached.guest_address == info.guest_address && cached.guest_size == info.guest_size &&
            cached.size == info.size && cached.resources.Covers(info.resources) &&
            IsVulkanFormatCompatible(cached.pixel_format, info.pixel_format) &&
            (cached.type == info.type || info.size == Extent3D{1, 1, 1}) &&
            (!exact_fmt || cached.pixel_format == info.pixel_format)) {
            image_id = id;
        }
    }

    // Else resolve the overlaps one by one, carrying the merged result.
    // Partition overlapping entries so containing parents and same-address mip 0 images are
    // processed before strictly-greater sub-mip images; otherwise a sub-mip encountered first
    // would be skipped while `merged_id` is still empty.
    int view_mip = -1;
    int view_slice = -1;
    ImageIds deferred_submips;
    if (!image_id) {
        if (overlapping.size() > 1) {
            std::stable_partition(overlapping.begin(), overlapping.end(), [&](ImageId id) {
                return slot_images[id].info.guest_address <= info.guest_address;
            });
        }
        for (const ImageId id : overlapping) {
            const ImageInfo& merged = image_id ? slot_images[image_id].info : info;
            const auto [resolved, mip, slice] = ResolveOverlap(merged, desc.type, id, image_id);
            if (resolved) {
                if (resolved != image_id || mip >= 0) {
                    view_mip = mip;
                    view_slice = slice;
                }
                image_id = resolved;
            } else if (!image_id && slot_images.is_allocated(id) &&
                       True(slot_images[id].flags & ImageFlagBits::Registered) &&
                       slot_images[id].info.guest_address > info.guest_address &&
                       slot_images[id].info.MipOf(info) >= 0) {
                deferred_submips.push_back(id);
            }
        }
    }
    if (image_id) {
        const Image& resolved = slot_images[image_id];
        const u32 eff_base_level = view_mip > 0 ? u32(view_mip) : desc.view_info.range.base.level;
        const u32 eff_base_layer = view_slice > 0 ? u32(view_slice) : desc.view_info.range.base.layer;
        const bool range_fits =
            eff_base_level + desc.view_info.range.extent.levels <= resolved.info.resources.levels &&
            eff_base_layer + desc.view_info.range.extent.layers <= resolved.info.resources.layers;
        if (exact_fmt && info.pixel_format != resolved.info.pixel_format) {
            image_id = {}; // the very format is needed
            view_mip = -1;
            view_slice = -1;
        } else if (!resolved.info.resources.Covers(info.resources) || !range_fits) {
            FreeImage(image_id); // picked up wrongly
            image_id = {};
            view_mip = -1;
            view_slice = -1;
            LOG_WARNING(Render_Vulkan,
                        "Image overlap resolve failed (resolved L{}x{} vs requested L{}x{}, view m{}+{} l{}+{})",
                        resolved.info.resources.levels, resolved.info.resources.layers,
                        info.resources.levels, info.resources.layers, eff_base_level,
                        desc.view_info.range.extent.levels, eff_base_layer,
                        desc.view_info.range.extent.layers);
        }
    }
    if (!image_id) {
        image_id = InsertImage(info);
        if (!deferred_submips.empty()) {
            RefreshImage(slot_images[image_id]);
            for (const ImageId sub_id : deferred_submips) {
                if (!slot_images.is_allocated(sub_id) ||
                    False(slot_images[sub_id].flags & ImageFlagBits::Registered)) {
                    continue;
                }
                (void)ResolveOverlap(slot_images[image_id].info, desc.type, sub_id, image_id);
            }
            TrackImage(image_id);
        }
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = CurrentTick();
    TouchImage(image);
    // A subresource of a larger image: where the view starts.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }
    found = FoundImage{
        .address = info.guest_address,
        .size = info.guest_size,
        .extent = info.size,
        .format = info.pixel_format,
        .type = info.type,
        .exact_fmt = exact_fmt,
        .binding = desc.type,
        .levels = info.resources.levels,
        .layers = info.resources.layers,
        .generation = registry_generation.load(std::memory_order_relaxed),
        .image_id = image_id,
        .image_uid = slot_images[image_id].image_uid,
        .view_mip = view_mip,
        .view_slice = view_slice,
    };
    return image_id;
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested, BindingType binding,
                                          ImageId cache_id) {
    Image& cached = slot_images[cache_id];
    if (!cached.info.props.is_depth && !requested.props.is_depth) {
        return {};
    }
    // Recreated with the other aspect or more subresources; else the view handles it.
    bool recreate = !cached.info.resources.Covers(requested.resources);
    switch (binding) {
    case BindingType::Texture:
        // A depth texture where the cache holds a color image of the same bits.
        recreate |= requested.props.is_depth && !cached.info.props.is_depth;
        break;
    case BindingType::Storage:
        recreate |= cached.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        ASSERT(!requested.props.is_depth);
        recreate |= cached.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // A color image becomes a depth image; a depth image needs the same aspects and bits.
        recreate |= !cached.info.props.is_depth;
        recreate |= cached.info.props.is_depth &&
                    (requested.props.has_stencil != cached.info.props.has_stencil ||
                     requested.num_bits != cached.info.num_bits);
        break;
    default:
        break;
    }
    if (!recreate) {
        return cache_id;
    }

    ImageInfo info = requested;
    info.resources = SubresourceExtent::Union(requested.resources, cached.info.resources);
    info.UpdateSize();
    const ImageId new_id = InsertImage(info);
    Image& image = slot_images[new_id];
    image.usage = cached.usage;
    image.flags &= ~ImageFlagBits::Dirty;
    // A depth buffer made from another image is not cleared on first use.
    image.info.meta_info.htile_clear_mask = 0;
    Image& old_cached = slot_images[cache_id];
    runtime.CopyColorAndDepth(&old_cached, &image);
    if (old_cached.binding.is_bound || old_cached.binding.is_target) {
        old_cached.binding.needs_rebind = 1;
        DemoteDirectImmutableLocked(cache_id, old_cached);
    }
    FreeImage(cache_id);
    return new_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& info,
                                                           BindingType binding, ImageId cache_id,
                                                           ImageId merged_id) {
    Image& cached = slot_images[cache_id];
    const ImageInfo& old = cached.info;
    const bool stale = CurrentTick() - cached.LastAccessTick() > TicksBeforeRemoval;
    const bool is_portrait_target = BbPortraitRemaster::IsRegisteredTargetFast(info.guest_address);

    if (info.guest_address == old.guest_address) {
        // Standalone offscreen SYSTEX_Menu_* portrait targets allocated in freed gameplay VRAM
        // must never alias a larger/different-extent or immutable gameplay asset at the same VA.
        if (is_portrait_target &&
            (old.size != info.size || old.resources != info.resources ||
             True(cached.flags & ImageFlagBits::DirectImmutable))) {
            if (stale || True(cached.flags & ImageFlagBits::DirectImmutable)) {
                FreeImage(cache_id);
            }
            return {merged_id, -1, -1};
        }
        // Different block layouts at one address: most likely memory reused from a pool.
        if (info.BlockDim() != old.BlockDim() ||
            info.num_bits * info.num_samples != old.num_bits * old.num_samples) {
            if (stale) {
                FreeImage(cache_id);
            }
            return {merged_id, -1, -1};
        }
        if (const ImageId depth_id = ResolveDepthOverlap(info, binding, cache_id)) {
            return {depth_id, -1, -1};
        }
        // A compressed view of an uncompressed image of the same block size, or either of them
        // 3D at the same size: a new image with the old contents.
        if ((info.props.is_block && !old.props.is_block) ||
            (info.guest_size == old.guest_size &&
             (info.type == Gcn::ImageType::Color3D || old.type == Gcn::ImageType::Color3D))) {
            return {ExpandImage(info, cache_id), -1, -1};
        }
        const bool only_pow2_padding =
            info.props.is_pow2 != old.props.is_pow2 && info.tile_mode == old.tile_mode &&
            info.size == old.size && info.pitch == old.pitch && info.resources.levels == 1 &&
            old.resources.levels == 1 && info.resources.layers == 1 && old.resources.layers == 1;
        // Another format, or not larger: a view of the image (only if existing levels & layers cover it).
        if (old.resources.Covers(info.resources) &&
            (info.pixel_format != old.pixel_format || info.guest_size <= old.guest_size ||
             only_pow2_padding)) {
            const ImageId result = merged_id ? merged_id : cache_id;
            const bool fits =
                slot_images[result].info.resources.Covers(info.resources) &&
                IsVulkanFormatCompatible(slot_images[result].info.pixel_format, info.pixel_format);
            return {fits ? result : ImageId{}, -1, -1};
        }
        // Same layout, extent, format, and tiling where the new descriptor only reports a
        // larger padded slice size (e.g. ColorBuffer GetColorSliceSize vs T# UpdateSize on a
        // 32x32 tiled array mip): expand once to track the larger guest_size so future lookups
        // hit the fast path with zero copies and zero assertion crashes.
        if (info.type == old.type && info.size == old.size && info.pitch == old.pitch &&
            info.tile_mode == old.tile_mode && info.pixel_format == old.pixel_format &&
            old.resources.Covers(info.resources) && info.guest_size > old.guest_size) {
            ImageInfo expanded = info;
            expanded.resources = SubresourceExtent::Union(info.resources, old.resources);
            if (expanded.resources != info.resources) {
                expanded.UpdateSize();
                if (expanded.guest_size < info.guest_size) {
                    expanded.guest_size = info.guest_size;
                }
            }
            return {ExpandImage(expanded, cache_id), -1, -1};
        }
        // More levels or layers on the same extent: expanded to cover both.
        if (info.type == old.type && info.size == old.size &&
            !old.resources.Covers(info.resources)) {
            ImageInfo expanded = info;
            expanded.resources = SubresourceExtent::Union(info.resources, old.resources);
            expanded.UpdateSize();
            return {ExpandImage(expanded, cache_id), -1, -1};
        }
        // Different extent at the same address whose subresources do not cover the new request:
        // guest pool memory reused for a different texture/target.
        if (info.size != old.size && !old.resources.Covers(info.resources)) {
            if (stale) {
                FreeImage(cache_id);
            }
            return {merged_id, -1, -1};
        }
        // Larger only by its tiling: the address reused for another image.
        if (info.tile_mode != old.tile_mode) {
            if (stale) {
                FreeImage(cache_id);
            }
            return {merged_id, -1, -1};
        }
        // Fallback for any other same-address pool reuse (e.g. differing type/alt_tile/pow2
        // padding with larger guest_size): never abort a live session; evict if stale and let
        // FindImage insert a clean image for the new descriptor.
        LOG_WARNING(Render_Vulkan,
                    "Same-address image overlap fallback at {:#x}: cached {}x{}x{} {} type {} "
                    "pitch {} L{} x{} S{} tile {} bits {} block {} size {:#x} pow2 {} alt {} "
                    "(unused {} ticks); requested {}x{}x{} {} type {} pitch {} L{} x{} S{} tile {} "
                    "bits {} block {} size {:#x} pow2 {} alt {}; binding {}, merged {}",
                    info.guest_address, old.size.width, old.size.height, old.size.depth,
                    vk::to_string(old.pixel_format), u64(old.type), old.pitch, old.resources.levels,
                    old.resources.layers, old.num_samples, u32(old.tile_mode), old.num_bits,
                    bool(old.props.is_block), old.guest_size, bool(old.props.is_pow2),
                    old.alt_tile, CurrentTick() - cached.LastAccessTick(), info.size.width,
                    info.size.height, info.size.depth, vk::to_string(info.pixel_format),
                    u64(info.type), info.pitch, info.resources.levels, info.resources.layers,
                    info.num_samples, u32(info.tile_mode), info.num_bits, bool(info.props.is_block),
                    info.guest_size, bool(info.props.is_pow2), info.alt_tile, u32(binding),
                    merged_id.index);
        if (stale) {
            FreeImage(cache_id);
        }
        return {merged_id, -1, -1};
    }

    if (info.guest_address > old.guest_address) {
        // A registered SYSTEX_Menu_* offscreen target is always a standalone surface, never a
        // mip/slice subresource of an older gameplay image whose pool memory was reclaimed.
        if (is_portrait_target) {
            if (stale || True(cached.flags & ImageFlagBits::DirectImmutable)) {
                FreeImage(cache_id);
            }
            return {{}, -1, -1};
        }
        // The requested image may be a subresource of the cached one.
        if (const s32 mip = info.MipOf(old); mip >= 0) {
            if (const s32 slice = info.SliceOf(old, mip); slice >= 0) {
                return {cache_id, mip, slice};
            }
        }
        // A chance overlap.
        if (stale) {
            FreeImage(cache_id);
        }
        return {{}, -1, -1};
    }

    // The cached image may be a subresource of the requested one.
    if (const s32 mip = old.MipOf(info); mip >= 0) {
        if (const s32 slice = old.SliceOf(info, mip); slice >= 0) {
            if (cached.binding.is_target) {
                // A part of it bound as a render target: rebound to the larger image.
                cached.binding.needs_rebind = 1;
                DemoteDirectImmutableLocked(cache_id, cached);
                if (merged_id) {
                    auto& merged_img = GetImage(merged_id);
                    merged_img.binding.is_target = 1;
                    DemoteDirectImmutableLocked(merged_id, merged_img);
                }
                FreeImage(cache_id);
                return {merged_id, -1, -1};
            }
            // Copied into the larger image once there is one.
            if (merged_id) {
                DemoteDirectImmutableLocked(merged_id, slot_images[merged_id]);
                runtime.CopyMip(&cached, &slot_images[merged_id], mip, slice);
                FreeImage(cache_id);
            }
        }
    }
    return {merged_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const ImageId new_id = InsertImage(info);
    Image& source = slot_images[image_id];
    Image& image = slot_images[new_id];
    RefreshImage(image);
    runtime.CopyImage(&source, &image);
    if (source.binding.is_bound || source.binding.is_target) {
        source.binding.needs_rebind = 1;
        DemoteDirectImmutableLocked(image_id, source);
    }
    FreeImage(image_id);
    TrackImage(new_id);
    return new_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid,
                                         size_t max_tail) {
    if (size == 0 || !registry.AnyPageActive(address, 1)) {
        return {};
    }
    ImageIds candidates;
    // Any registered image with `guest_address == address` covers `[address, address + 1)`, so
    // probing 1 byte avoids scanning tens of 1 MiB pages on 15-30 MiB render-target copies.
    ForEachImageInRegion(address, 1, [&](ImageId id, Image& image) {
        if (image.info.guest_address == address && (!ensure_valid || image.SafeToDownload())) {
            candidates.push_back(id);
        }
    });
    // One candidate is taken as is (its size may differ from the buffer's a little).
    if (candidates.size() == 1) {
        return candidates.back();
    }
    {
        ImageId exact{};
        u64 best_tick = 0;
        for (const ImageId id : candidates) {
            const Image& img = slot_images[id];
            const u64 last_tick = img.LastAccessTick();
            if (img.info.guest_size == size && (!exact || last_tick >= best_tick)) {
                exact = id;
                best_tick = last_tick;
            }
        }
        if (exact) {
            return exact;
        }
    }
    const size_t effective_max_tail = max_tail != 0 ? max_tail : (512ull << 10);
    {
        ImageId best{};
        size_t best_size = 0;
        u64 best_tick = 0;
        for (const ImageId id : candidates) {
            const Image& img = slot_images[id];
            const size_t guest_size = img.info.guest_size;
            const u64 last_tick = img.LastAccessTick();
            if (guest_size <= size && size - guest_size <= effective_max_tail &&
                (guest_size > best_size ||
                 (guest_size == best_size && last_tick >= best_tick))) {
                best = id;
                best_size = guest_size;
                best_tick = last_tick;
            }
        }
        if (best) {
            return best;
        }
    }
    {
        ImageId sub_best{};
        u64 best_tick = 0;
        for (const ImageId id : candidates) {
            const Image& img = slot_images[id];
            const u64 last_tick = img.LastAccessTick();
            bool matches_sub = false;
            if (img.info.resources.layers > 1) {
                const size_t slice_size = img.info.guest_size / img.info.resources.layers;
                if (slice_size <= size && size - slice_size <= effective_max_tail) {
                    matches_sub = true;
                }
            }
            if (!matches_sub && img.info.resources.levels > 1 && !img.info.mips_layout.empty()) {
                const size_t mip0_size = img.info.mips_layout[0].size;
                if (mip0_size <= size && size - mip0_size <= effective_max_tail) {
                    matches_sub = true;
                }
            }
            if (matches_sub && (!sub_best || last_tick >= best_tick)) {
                sub_best = id;
                best_tick = last_tick;
            }
        }
        if (sub_best) {
            return sub_best;
        }
    }
    if (!candidates.empty() && ensure_valid) {
        LOG_WARNING(Render_Vulkan, "No image of exactly {:#x}+{:#x}", address, size);
    }
    return {};
}

std::pair<ImageId, s32> TextureCache::FindImageSliceFromRange(VAddr address, size_t size) {
    constexpr size_t MaxSliceTail = 512ull << 10;
    std::pair<ImageId, s32> found{{}, -1};
    u64 best_tick = 0;
    bool best_exact = false;
    ForEachImageInRegion(address, size, [&](ImageId id, Image& image) {
        if (image.info.resources.levels == 1 && image.info.resources.layers > 1) {
            const size_t slice_size = image.info.guest_size / image.info.resources.layers;
            if (slice_size > 0 && slice_size <= size && size - slice_size <= MaxSliceTail &&
                address >= image.info.guest_address) {
                const u64 offset = address - image.info.guest_address;
                if (offset % slice_size == 0) {
                    const u64 layer = offset / slice_size;
                    if (layer < image.info.resources.layers) {
                        const bool is_exact = (slice_size == size);
                        const u64 last_tick = image.LastAccessTick();
                        if (found.second < 0 || (is_exact && !best_exact) ||
                            (is_exact == best_exact && last_tick >= best_tick)) {
                            found = {id, static_cast<s32>(layer)};
                            best_tick = last_tick;
                            best_exact = is_exact;
                        }
                    }
                }
            }
        }
    });
    return found;
}

void TextureCache::QueueDownload(ImageId image_id) {
    std::scoped_lock lk{download_mutex};
    download_images.emplace(image_id);
    downloads_queued.store(true, std::memory_order_release);
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc, ViewMemo* memo,
                                     bool refresh) {
    Image& image = slot_images[image_id];
    WatchImage(image, refresh ? "texture (refresh)" : "texture (no refresh)");
    if (desc.type == BindingType::Storage) {
        const bool was_gpu_rt = image.IsBindlessGpuRenderTarget();
        if (True(image.flags & ImageFlagBits::SharedHotPage)) {
            std::scoped_lock lock{mutex};
            UntrackImage(image_id);
            image.flags &= ~ImageFlagBits::SharedHotPage;
        }
        if (True(image.flags & ImageFlagBits::DirectImmutable)) {
            DemoteDirectImmutable(image_id);
        }
        image.usage.storage = 1;
        if (!was_gpu_rt) {
            std::scoped_lock lock{mutex};
            image.flags = (image.flags | ImageFlagBits::GpuModified) & ~ImageFlagBits::CpuUploadedTex;
            DetachImageBindlessViewsLocked(image);
        } else {
            image.flags = (image.flags | ImageFlagBits::GpuModified) & ~ImageFlagBits::CpuUploadedTex;
        }
        image.prompt_icon_checked = false;
        image.gpu_write_tick = CurrentTick();
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            QueueDownload(image_id);
        }
    }
    if (refresh) {
        UpdateImage(image_id);
    }
    if (!memo || BbToggle::Disabled(BbToggle::TextureViewMemo)) {
        return image.FindView(desc.view_info);
    }
    if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id &&
        slot_image_views.is_allocated(memo->view_id) &&
        slot_image_views[memo->view_id].info == desc.view_info) {
        return slot_image_views[memo->view_id];
    }
    ImageView& view = image.FindView(desc.view_info);
    const auto& ids = image.backing->image_view_ids;
    const u32 last = image.backing->last_view;
    memo->image_id = image_id;
    memo->backing = image.backing;
    memo->view_id =
        last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last] : ids.back();
    return view;
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc, ViewMemo* memo) {
    Image& image = slot_images[image_id];
    WatchImage(image, "render target");
    const bool was_gpu_rt = image.IsBindlessGpuRenderTarget();
    if (True(image.flags & ImageFlagBits::SharedHotPage)) {
        std::scoped_lock lock{mutex};
        UntrackImage(image_id);
        image.flags &= ~ImageFlagBits::SharedHotPage;
    }
    if (True(image.flags & ImageFlagBits::DirectImmutable)) {
        DemoteDirectImmutable(image_id);
    }
    image.usage.render_target = 1;
    if (!was_gpu_rt) {
        std::scoped_lock lock{mutex};
        image.flags = (image.flags | ImageFlagBits::GpuModified) & ~ImageFlagBits::CpuUploadedTex;
        DetachImageBindlessViewsLocked(image);
    } else {
        image.flags = (image.flags | ImageFlagBits::GpuModified) & ~ImageFlagBits::CpuUploadedTex;
    }
    image.prompt_icon_checked = false;
    image.gpu_write_tick = CurrentTick();
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        QueueDownload(image_id);
    }
    image.usage.render_target = 1;
    UpdateImage(image_id);
    if (bbcoop_active() && bbcoop_portrait_offscreen_wanted() != 0) {
        NotePortraitTexture(image);
    }
    // Its metadata surfaces.
    if (const VAddr cmask = desc.info.meta_info.cmask_addr) {
        surface_metas.emplace(cmask, MetaInfo{.type = MetaType::CMask});
        image.info.meta_info.cmask_addr = cmask;
    }
    if (const VAddr fmask = desc.info.meta_info.fmask_addr) {
        surface_metas.emplace(fmask, MetaInfo{.type = MetaType::FMask});
        image.info.meta_info.fmask_addr = fmask;
    }
    if (!memo || BbToggle::Disabled(BbToggle::TextureViewMemo)) {
        return image.FindView(desc.view_info, false);
    }
    if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id &&
        slot_image_views.is_allocated(memo->view_id) &&
        slot_image_views[memo->view_id].info == desc.view_info) {
        return slot_image_views[memo->view_id];
    }
    ImageView& view = image.FindView(desc.view_info, false);
    const auto& ids = image.backing->image_view_ids;
    const u32 last = image.backing->last_view;
    memo->image_id = image_id;
    memo->backing = image.backing;
    memo->view_id =
        last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last] : ids.back();
    return view;
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc, ViewMemo* memo) {
    Image& image = slot_images[image_id];
    WatchImage(image, "depth target");
    const bool was_gpu_rt = image.IsBindlessGpuRenderTarget();
    if (True(image.flags & ImageFlagBits::SharedHotPage)) {
        std::scoped_lock lock{mutex};
        UntrackImage(image_id);
        image.flags &= ~ImageFlagBits::SharedHotPage;
    }
    if (True(image.flags & ImageFlagBits::DirectImmutable)) {
        DemoteDirectImmutable(image_id);
    }
    image.usage.depth_target = 1;
    if (!was_gpu_rt) {
        std::scoped_lock lock{mutex};
        image.flags = (image.flags | ImageFlagBits::GpuModified) & ~ImageFlagBits::CpuUploadedTex;
        DetachImageBindlessViewsLocked(image);
    } else {
        image.flags = (image.flags | ImageFlagBits::GpuModified) & ~ImageFlagBits::CpuUploadedTex;
    }
    image.prompt_icon_checked = false;
    image.gpu_write_tick = CurrentTick();
    image.usage.depth_target = 1;
    UpdateImage(image_id);
    if (const VAddr htile = desc.info.meta_info.htile_addr) {
        surface_metas.emplace(htile, MetaInfo{.type = MetaType::HTile,
                                              .clear_mask = image.info.meta_info.htile_clear_mask});
        image.info.meta_info.htile_addr = htile;
    }
    // The stencil surface: an image of its own (a placeholder of no format) linked to the depth.
    // V3.1: Cache stencil_id + stencil_uid on the depth image so we avoid scanning 900+ pages
    // of the 2560x1440 stencil buffer via ForEachImageInRegion on every depth pass.
    if (desc.info.stencil_addr != 0) {
        std::scoped_lock lock{mutex};
        ImageId stencil_id{};
        if (image.stencil_id && slot_images.is_allocated(image.stencil_id)) {
            const Image& cached_st = slot_images[image.stencil_id];
            if (cached_st.image_uid == image.stencil_uid &&
                True(cached_st.flags & ImageFlagBits::Registered) &&
                cached_st.info.guest_address == desc.info.stencil_addr) {
                stencil_id = image.stencil_id;
            }
        }
        if (!stencil_id) {
            ForEachImageInRegion(desc.info.stencil_addr, desc.info.stencil_size,
                                 [&](ImageId id, Image& candidate) {
                                     if (candidate.info.guest_address == desc.info.stencil_addr) {
                                         stencil_id = id;
                                     }
                                 });
            if (!stencil_id) {
                ImageInfo info{};
                info.guest_address = desc.info.stencil_addr;
                info.guest_size = desc.info.stencil_size;
                info.size = desc.info.size;
                stencil_id = InsertImage(info);
            }
            image.stencil_id = stencil_id;
            image.stencil_uid = slot_images[stencil_id].image_uid;
        }
        Image& stencil = slot_images[stencil_id];
        TouchImage(stencil);
        stencil.AssociateDepth(image_id, image.image_uid);
    }
    if (!memo || BbToggle::Disabled(BbToggle::TextureViewMemo)) {
        return image.FindView(desc.view_info, false);
    }
    if (memo->image_id == image_id && memo->backing == image.backing && memo->view_id &&
        slot_image_views.is_allocated(memo->view_id) &&
        slot_image_views[memo->view_id].info == desc.view_info) {
        return slot_image_views[memo->view_id];
    }
    ImageView& view = image.FindView(desc.view_info, false);
    const auto& ids = image.backing->image_view_ids;
    const u32 last = image.backing->last_view;
    memo->image_id = image_id;
    memo->backing = image.backing;
    memo->view_id =
        last < ids.size() && &slot_image_views[ids[last]] == &view ? ids[last] : ids.back();
    return view;
}

ImageId TextureCache::GetAssociatedDepth(Image& image) {
    if (!image.depth_id) {
        return {};
    }
    if (slot_images.is_allocated(image.depth_id)) {
        const Image& depth = slot_images[image.depth_id];
        if (depth.image_uid == image.depth_uid && True(depth.flags & ImageFlagBits::Registered)) {
            return image.depth_id;
        }
    }
    image.DisassociateDepth(); // that depth image is gone
    return {};
}

vk::Sampler TextureCache::GetSampler(const Gcn::Sampler& raw_sampler,
                                     Gcn::BorderColorBuffer border_color_base, bool is_depth,
                                     float extra_lod_bias) {
    Gcn::Sampler sampler = raw_sampler;
    reinterpret_cast<u32*>(&sampler)[3] &= ~DirectTextures::kSamplerTagMask;
    struct SamplerMemo {
        Gcn::Sampler sampler{};
        u32 is_depth = ~0u;
        u32 lod_bias_bits = 0;
        u64 tick = ~0ull;
        vk::Sampler handle{};
    };
    static constexpr size_t kMemoSize = 256;
    thread_local std::unique_ptr<std::array<SamplerMemo, kMemoSize>> tls_memo_ptr;
    if (!tls_memo_ptr) [[unlikely]] {
        tls_memo_ptr = std::make_unique<std::array<SamplerMemo, kMemoSize>>();
    }
    auto& tls_memo = *tls_memo_ptr;
    const u32 depth_flag = u32(is_depth);
    const u32 bias_bits = std::bit_cast<u32>(extra_lod_bias);
    u64 raw[2];
    std::memcpy(raw, &sampler, sizeof(raw));
    const u64 fast_hash = (raw[0] ^ (raw[1] * 0x9E3779B97F4A7C15ull)) ^
                          ((u64(depth_flag) << 32) | bias_bits) * 0xBF58476D1CE4E5B9ull;
    auto& memo = tls_memo[(fast_hash ^ (fast_hash >> 32)) & (kMemoSize - 1)];
    if (memo.tick == gc_tick && memo.is_depth == depth_flag && memo.lod_bias_bits == bias_bits &&
        memo.sampler == sampler && memo.handle) [[likely]] {
        return memo.handle;
    }

    // Compare and plain uses of one S# need samplers of their own, so do other LOD biases.
    const u64 key = HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                u64(bias_bits));
    std::scoped_lock lock{samplers_mutex};
    const auto [it, created] =
        samplers.try_emplace(key, instance, sampler, border_color_base, is_depth, extra_lod_bias);
    if (created) {
        it.value().lru_id = sampler_lru.Insert(key, gc_tick);
        sampler_count.store(static_cast<u32>(samplers.size()), std::memory_order_relaxed);
    } else {
        sampler_lru.Touch(it->second.lru_id, gc_tick);
    }
    const vk::Sampler handle = it->second.Handle();
    memo.sampler = sampler;
    memo.is_depth = depth_flag;
    memo.lod_bias_bits = bias_bits;
    memo.tick = gc_tick;
    memo.handle = handle;
    return handle;
}

vk::Sampler TextureCache::GetSamplerMt(const Gcn::Sampler& sampler,
                                       Gcn::BorderColorBuffer border_color_base, bool is_depth,
                                       float extra_lod_bias) {
    const u32 bias_bits = std::bit_cast<u32>(extra_lod_bias);
    const u64 key = HashCombine(HashCombine(XXH3_64bits(&sampler, sizeof(sampler)), is_depth),
                                u64(bias_bits));
    const u64 tick = atomic_gc_tick.load(std::memory_order_relaxed);
    std::scoped_lock lock{samplers_mutex};
    const auto [it, created] =
        samplers.try_emplace(key, instance, sampler, border_color_base, is_depth, extra_lod_bias);
    if (created) {
        it.value().lru_id = sampler_lru.Insert(key, tick);
        sampler_count.store(static_cast<u32>(samplers.size()), std::memory_order_relaxed);
    } else {
        sampler_lru.Touch(it->second.lru_id, tick);
    }
    return it->second.Handle();
}

vk::ImageView TextureCache::TryResolveDirectImmutableViewMt(const Gcn::Image& clean_sharp,
                                                            const Shader::ImageResource& res,
                                                            ImageId* out_id) {
    if (out_id) {
        *out_id = {};
    }
    if (!clean_sharp.Valid() || clean_sharp.Address() == 0 || clean_sharp.IsMsaa() ||
        res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
        return {};
    }
    const auto valid_swizzle = [](u64 sel) noexcept {
        return sel <= u64(Gcn::CompSwizzle::Alpha) && sel != 2 && sel != 3;
    };
    if (!valid_swizzle(clean_sharp.dst_sel_x) || !valid_swizzle(clean_sharp.dst_sel_y) ||
        !valid_swizzle(clean_sharp.dst_sel_z) || !valid_swizzle(clean_sharp.dst_sel_w)) {
        return {};
    }
    if (Vulkan::GcnToVk::TrySurfaceFormat(clean_sharp.GetDataFmt(), clean_sharp.GetNumberFmt()) ==
        vk::Format::eUndefined) {
        return {};
    }

    ImageDesc desc{clean_sharp, res};
    if (desc.info.guest_address == 0 || desc.info.guest_size == 0) {
        return {};
    }

    std::scoped_lock lock{mutex};
    const auto it = direct_assets_by_addr.find(desc.info.guest_address);
    if (it == direct_assets_by_addr.end()) {
        return {};
    }
    const ImageId id = it->second;
    if (!id || !slot_images.is_allocated(id)) {
        direct_assets_by_addr.erase(it);
        return {};
    }
    const Image& img = slot_images[id];
    if (False(img.flags & ImageFlagBits::DirectImmutable)) {
        direct_assets_by_addr.erase(it);
        return {};
    }
    constexpr auto Required = ImageFlagBits::Registered | ImageFlagBits::DirectImmutable;
    constexpr auto BadFlags =
        ImageFlagBits::Dirty | ImageFlagBits::GpuModified | ImageFlagBits::SharedHotPage;
    if ((img.flags & Required) != Required || True(img.flags & BadFlags) ||
        img.info.props.is_depth || img.scene_proxy || img.prompt_icon || img.prompt_atlas ||
        img.MaybePromptIcon() || img.binding.needs_rebind || img.binding.force_general ||
        img.binding.is_target || !img.backing ||
        !img.backing->subresource_states.empty() ||
        img.backing->state.layout != vk::ImageLayout::eShaderReadOnlyOptimal ||
        img.backing->state.access_mask != vk::AccessFlagBits2::eShaderRead ||
        img.info.pixel_format != desc.info.pixel_format ||
        img.info.size.width != desc.info.size.width ||
        img.info.size.height != desc.info.size.height ||
        img.info.num_samples != desc.info.num_samples) {
        return {};
    }
    const vk::ImageView view = img.TryFindExistingViewMt(desc.view_info);
    if (!view) {
        return {};
    }
    NoteMtImageAccess(img);
    if (out_id) {
        *out_id = id;
    }
    return view;
}

ImageId TextureCache::TryFindExistingImageLocked(ImageDesc& desc) const {
    const ImageInfo& info = desc.info;
    if (info.guest_address == 0 || info.guest_size == 0) {
        return {};
    }
    const auto depth_compatible_no_recreate = [&](const ImageInfo& cached) noexcept -> bool {
        if (!cached.props.is_depth && !info.props.is_depth) {
            return true;
        }
        if (cached.resources < info.resources) {
            return false;
        }
        switch (desc.type) {
        case BindingType::Texture:
            return !(info.props.is_depth && !cached.props.is_depth);
        case BindingType::Storage:
            return !cached.props.is_depth;
        case BindingType::RenderTarget:
            return !cached.props.is_depth && !info.props.is_depth;
        case BindingType::DepthTarget:
            return cached.props.is_depth && info.props.has_stencil == cached.props.has_stencil &&
                   info.num_bits == cached.num_bits;
        default:
            return false;
        }
    };

    ImageIds overlapping;
    registry.ForEachPage(info.guest_address, info.guest_size, [&](const ImageRegistry::Ids& ids) {
        for (const ImageId id : ids) {
            const Image& cand = slot_images[id];
            if (cand.info.pixel_format == vk::Format::eUndefined ||
                !cand.Overlaps(info.guest_address, info.guest_size)) {
                continue;
            }
            if (std::ranges::find(overlapping, id) == overlapping.end()) {
                overlapping.push_back(id);
            }
        }
        return false;
    });
    if (overlapping.empty()) {
        return {};
    }

    ImageId image_id{};
    for (const ImageId id : overlapping) {
        const ImageInfo& cached = slot_images[id].info;
        if (cached.guest_address == info.guest_address && cached.guest_size == info.guest_size &&
            cached.size == info.size && depth_compatible_no_recreate(cached) &&
            IsVulkanFormatCompatible(cached.pixel_format, info.pixel_format) &&
            (cached.type == info.type || info.size == Extent3D{1, 1, 1})) {
            image_id = id;
        }
    }

    int view_mip = -1;
    int view_slice = -1;
    if (!image_id) {
        const u64 cur_tick = CurrentTick();
        for (const ImageId id : overlapping) {
            const Image& cand = slot_images[id];
            const ImageInfo& old = cand.info;
            const bool stale = cur_tick - cand.LastAccessTick() > TicksBeforeRemoval;
            const ImageInfo& merged = image_id ? slot_images[image_id].info : info;

            if (merged.guest_address == old.guest_address) {
                if (merged.BlockDim() != old.BlockDim() ||
                    merged.num_bits * merged.num_samples != old.num_bits * old.num_samples) {
                    if (!stale) {
                        return {};
                    }
                    continue;
                }
                if (!depth_compatible_no_recreate(old)) {
                    return {};
                }
                if ((merged.props.is_block && !old.props.is_block) ||
                    (merged.guest_size == old.guest_size &&
                     (merged.type == Gcn::ImageType::Color3D ||
                      old.type == Gcn::ImageType::Color3D) &&
                     merged.type != old.type)) {
                    return {};
                }
                const bool only_pow2_padding =
                    merged.props.is_pow2 != old.props.is_pow2 &&
                    merged.tile_mode == old.tile_mode && merged.size == old.size &&
                    merged.pitch == old.pitch && merged.resources.levels == 1 &&
                    old.resources.levels == 1 && merged.resources.layers == 1 &&
                    old.resources.layers == 1;
                if (merged.pixel_format != old.pixel_format || merged.guest_size <= old.guest_size ||
                    only_pow2_padding) {
                    const ImageId res_id = image_id ? image_id : id;
                    if (!IsVulkanFormatCompatible(slot_images[res_id].info.pixel_format,
                                                  merged.pixel_format)) {
                        return {};
                    }
                    if (!image_id) {
                        view_mip = -1;
                        view_slice = -1;
                    }
                    image_id = res_id;
                    continue;
                }
                return {};
            }

            if (merged.guest_address > old.guest_address) {
                if (const s32 mip = merged.MipOf(old); mip >= 0) {
                    if (const s32 slice = merged.SliceOf(old, mip); slice >= 0) {
                        if (!depth_compatible_no_recreate(old) ||
                            !IsVulkanFormatCompatible(old.pixel_format, merged.pixel_format)) {
                            return {};
                        }
                        image_id = id;
                        view_mip = mip;
                        view_slice = slice;
                        continue;
                    }
                }
                if (!stale) {
                    return {};
                }
                continue;
            }

            if (const s32 mip = old.MipOf(merged); mip >= 0) {
                if (const s32 slice = old.SliceOf(merged, mip); slice >= 0) {
                    return {};
                }
            }
            if (image_id) {
                continue;
            }
            if (!stale) {
                return {};
            }
        }
    }

    if (!image_id || slot_images[image_id].info.resources < info.resources) {
        return {};
    }
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }
    return image_id;
}

bool TextureCache::TryInspectTargetMt(ImageDesc& desc, ImageId& out_id, ImageInfo& out_info,
                                      u32& out_backing_samples, vk::Format& out_backing_fmt,
                                      vk::ImageAspectFlags& out_aspect_mask,
                                      bool& out_has_scene_proxy, MtRejectDiag* out_diag,
                                      vk::Extent2D* out_host_extent) {
    out_id = {};
    if (out_diag) {
        *out_diag = {
            .substep = 0,
            .flags = 0,
            .width = desc.info.size.width,
            .height = desc.info.size.height,
            .guest_size = desc.info.guest_size,
        };
    }
    if (desc.info.guest_address == 0 || desc.info.guest_size == 0) {
        if (out_diag) {
            out_diag->substep = 1;
        }
        return false;
    }
    std::scoped_lock lock{mutex};
    const ImageId id = TryFindExistingImageLocked(desc);
    if (!id || !slot_images.is_allocated(id)) {
        if (out_diag) {
            out_diag->substep = 2;
        }
        return false;
    }
    const Image& img = slot_images[id];
    if (out_diag) {
        out_diag->flags = u32(img.flags);
        out_diag->width = img.info.size.width;
        out_diag->height = img.info.size.height;
        out_diag->guest_size = img.info.guest_size;
    }
    if (!True(img.flags & ImageFlagBits::Registered) || True(img.flags & ImageFlagBits::Dirty) ||
        img.binding.needs_rebind || !img.backing) {
        if (out_diag) {
            out_diag->substep = 3;
        }
        return false;
    }
    const bool samples_ok = (img.backing->num_samples > 1) == (desc.info.num_samples > 1);
    const bool format_ok =
        desc.info.props.is_depth
            ? (img.info.props.is_depth && img.info.num_bits == desc.info.num_bits &&
               img.info.props.has_stencil == desc.info.props.has_stencil)
            : IsVulkanFormatCompatible(img.info.pixel_format, desc.view_info.format);
    if (!samples_ok || !format_ok) {
        if (out_diag) {
            out_diag->substep = 4;
        }
        return false;
    }
    NoteMtImageAccess(img);
    out_id = id;
    out_info = img.info;
    out_backing_samples = img.backing->num_samples;
    out_backing_fmt = img.backing->image.image_ci.format;
    out_aspect_mask = img.aspect_mask;
    out_has_scene_proxy = img.scene_proxy;
    if (out_host_extent) {
        out_host_extent->width = img.backing->image.image_ci.extent.width;
        out_host_extent->height = img.backing->image.image_ci.extent.height;
    }
    return true;
}

bool TextureCache::TryResolveSceneSrvViewMt(
    const Gcn::Image& clean_sharp, const Shader::ImageResource& res, bool reduced_scene_active,
    const Vulkan::SceneTargets* scene_targets, ImageId& out_id, u64& out_uid,
    vk::ImageView& out_view, vk::ImageLayout& out_layout, SubresourceRange& out_range,
    bool& out_needs_stage_b_transit, MtRejectDiag* out_diag) {
    out_id = {};
    out_uid = 0;
    out_view = vk::ImageView{};
    out_layout = vk::ImageLayout::eUndefined;
    out_needs_stage_b_transit = false;
    if (out_diag) {
        *out_diag = {};
    }
    const auto fail = [&](u8 sub) noexcept {
        if (out_diag) {
            out_diag->substep = sub;
        }
        return false;
    };

    if (!clean_sharp.Valid() || clean_sharp.Address() == 0 || clean_sharp.IsMsaa() ||
        res.is_written || res.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
        return fail(2);
    }
    const auto valid_swizzle = [](u64 sel) noexcept {
        return sel <= u64(Gcn::CompSwizzle::Alpha) && sel != 2 && sel != 3;
    };
    if (!valid_swizzle(clean_sharp.dst_sel_x) || !valid_swizzle(clean_sharp.dst_sel_y) ||
        !valid_swizzle(clean_sharp.dst_sel_z) || !valid_swizzle(clean_sharp.dst_sel_w)) {
        return fail(2);
    }
    if (Vulkan::GcnToVk::TrySurfaceFormat(clean_sharp.GetDataFmt(), clean_sharp.GetNumberFmt()) ==
        vk::Format::eUndefined) {
        return fail(2);
    }

    ImageDesc desc{clean_sharp, res};
    if (out_diag) {
        out_diag->width = desc.info.size.width;
        out_diag->height = desc.info.size.height;
        out_diag->guest_size = desc.info.guest_size;
    }
    if (desc.info.guest_address == 0 || desc.info.guest_size == 0) {
        return fail(2);
    }

    std::scoped_lock lock{mutex};
    const ImageId id = TryFindExistingImageLocked(desc);
    if (!id || !slot_images.is_allocated(id)) {
        return fail(3);
    }
    Image& img = slot_images[id];
    if (out_diag) {
        out_diag->flags = u32(img.flags);
        out_diag->width = img.info.size.width;
        out_diag->height = img.info.size.height;
        out_diag->guest_size = img.info.guest_size;
    }
    if (!True(img.flags & ImageFlagBits::Registered) || True(img.flags & ImageFlagBits::Dirty)) {
        return fail(4);
    }
    if (img.prompt_icon || img.prompt_atlas || img.MaybePromptIcon()) {
        return fail(5);
    }
    if (img.binding.needs_rebind || img.binding.force_general || !img.backing) {
        return fail(6);
    }
    if (True(img.flags & ImageFlagBits::SharedHotPage)) {
        if (True(img.flags & ImageFlagBits::GpuModified) || img.hash == 0 ||
            img.info.guest_size == 0 || img.info.guest_size > kSharedHotPageMaxBytes) {
            return fail(7);
        }
        const u64 cur_gc = atomic_gc_tick.load(std::memory_order_relaxed);
        if (img.hot_check_tick != cur_gc) {
            if (ComputeSmallOrSampleHash(img.info) != img.hash) {
                return fail(8);
            }
            img.hot_check_tick = cur_gc;
        }
    }
    if (reduced_scene_active && scene_targets &&
        (img.scene_proxy ||
         scene_targets->EligibleInfoMt(img.info, img.backing->num_samples,
                                       img.backing->image.image_ci.format, img.aspect_mask))) {
        return fail(9);
    }
    const vk::ImageView view = img.TryFindExistingViewMt(desc.view_info);
    if (!view) {
        return fail(10);
    }
    NoteMtImageAccess(img);

    const bool already_settled_ro =
        !img.info.props.is_depth && !img.scene_proxy &&
        !img.binding.is_target && !img.binding.force_general &&
        !True(img.flags & ImageFlagBits::GpuModified) && img.backing->subresource_states.empty() &&
        img.backing->state.layout == vk::ImageLayout::eShaderReadOnlyOptimal &&
        img.backing->state.access_mask == vk::AccessFlagBits2::eShaderRead;

    out_id = id;
    out_uid = img.image_uid;
    out_view = view;
    out_layout = img.info.props.is_depth ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                         : vk::ImageLayout::eShaderReadOnlyOptimal;
    out_range = desc.view_info.range;
    out_needs_stage_b_transit = !already_settled_ro;
    return true;
}

TextureCache::DirectAssetDiag TextureCache::InspectDirectAssetForBindlessDiag(
    VAddr guest_addr, bool is_srgb, u64 query_view_handle) noexcept {
    DirectAssetDiag out{};
    if (guest_addr == 0u) {
        return out;
    }
    std::scoped_lock lock{mutex};
    ForEachImageInRegion(guest_addr, 1u, [&](ImageId, Image& image) {
        if (image.info.guest_address == guest_addr &&
            True(image.flags & ImageFlagBits::Registered)) {
            ++out.overlap_count;
            if (query_view_handle != 0u && !out.query_view_same_backing && image.backing) {
                for (const ImageViewId vid : image.backing->image_view_ids) {
                    if (!vid || !slot_image_views.is_allocated(vid)) {
                        continue;
                    }
                    const ImageView& v = slot_image_views[vid];
                    if (v.image_view &&
                        reinterpret_cast<u64>(static_cast<VkImageView>(*v.image_view)) ==
                            query_view_handle) {
                        out.query_view_same_backing = true;
                        break;
                    }
                }
            }
        }
    });
    const auto it = direct_assets_by_addr.find(guest_addr);
    if (it == direct_assets_by_addr.end() || !it->second || !slot_images.is_allocated(it->second)) {
        return out;
    }
    const Image& img = slot_images[it->second];
    if (False(img.flags & ImageFlagBits::Registered)) {
        return out;
    }
    out.found = true;
    out.width = img.info.size.width;
    out.height = img.info.size.height;
    out.vk_format = static_cast<u32>(img.info.pixel_format);
    out.flags = static_cast<u32>(img.flags);
    if (img.backing) {
        const u32 guest_levels = std::max(1u, img.info.resources.levels);
        u8 best_prio = 0u;
        for (const ImageViewId vid : img.backing->image_view_ids) {
            if (!vid || !slot_image_views.is_allocated(vid)) {
                continue;
            }
            const ImageView& v = slot_image_views[vid];
            if (!v.image_view) {
                continue;
            }
            ++out.backing_view_count;
            const u64 vh = reinterpret_cast<u64>(static_cast<VkImageView>(*v.image_view));
            if (query_view_handle != 0u && vh == query_view_handle) {
                out.query_view_same_backing = true;
            }
            if (v.info.type != Gcn::ImageType::Color2D || v.info.is_storage) {
                continue;
            }
            const bool v_srgb = v.BindlessIsSrgb();
            if (v_srgb != is_srgb) {
                continue;
            }
            const bool is_full =
                (v.info.range.base.level == 0u && v.info.range.extent.levels >= guest_levels);
            const u8 prio = is_full ? u8{2u} : u8{1u};
            if (prio >= best_prio) {
                best_prio = prio;
                out.vk_view_handle = vh;
            }
        }
    }
    return out;
}

void TextureCache::MarkDirectImmutableAsset(ImageId image_id,
                                            const ImageViewInfo* ensure_sampled_view) {
    if (!image_id || !slot_images.is_allocated(image_id)) {
        return;
    }
    {
        const Image& fast_img = slot_images[image_id];
        const u32 flags =
            __atomic_load_n(reinterpret_cast<const u32*>(&fast_img.flags), __ATOMIC_ACQUIRE);
        constexpr u32 kReady =
            u32(ImageFlagBits::Registered) | u32(ImageFlagBits::DirectImmutable);
        if ((flags & kReady) == kReady && (flags & u32(ImageFlagBits::GpuModified)) == 0u &&
            !fast_img.MaybePromptIcon() &&
            (!ensure_sampled_view ||
             (fast_img.backing && !fast_img.backing->image_view_ids.empty())) &&
            fast_img.track_addr == fast_img.guest_begin &&
            fast_img.track_addr_end == fast_img.guest_end) {
            return;
        }
    }
    std::scoped_lock lock{mutex};
    if (!slot_images.is_allocated(image_id)) {
        return;
    }
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    // Clear `GpuModified` BEFORE calling `FindView` so newly created sampled views register in
    // Set 2 BindlessRegistry with `is_gpu_rt = 0` and `lookup_eligible = true` (rather than being
    // misclassified as GPU render targets after `DirectUploadTextureSubresource`).
    if (False(image.flags & ImageFlagBits::DirectImmutable)) {
        UntrackImage(image_id);
        image.flags |= ImageFlagBits::DirectImmutable;
    }
    image.flags &= ~(ImageFlagBits::Dirty | ImageFlagBits::MaybeCpuDirty |
                     ImageFlagBits::SharedHotPage | ImageFlagBits::GpuModified);
    if (ensure_sampled_view && image.backing) {
        (void)image.FindView(*ensure_sampled_view, false);
    }
    // Non-destructively promote any pre-existing sampled views created on earlier mip uploads
    // while `GpuModified` was still temporarily set.
    if (image.backing) {
        for (const ImageViewId vid : image.backing->image_view_ids) {
            if (vid && slot_image_views.is_allocated(vid)) {
                slot_image_views[vid].PromoteBindlessFromGpuRt(image);
            }
        }
    }
    if (image.MaybePromptIcon() && image.info.guest_address != 0) {
        image.prompt_icon =
            u8(BbPrompts::IconOf(std::bit_cast<const u8*>(image.info.guest_address), 1024));
        image.prompt_icon_checked = true;
    }
    if (image.info.guest_address != 0 && image.info.guest_size != 0) {
        direct_assets_by_addr[image.info.guest_address] = image_id;
        buffer_cache.NotePreciseUpload(image.info.guest_address, image.info.guest_size);
    }
    TrackImage(image_id);
    TouchImage(image);
}

void TextureCache::PromoteImageBindlessViewsFromGpuRt(ImageId image_id) noexcept {
    if (!image_id) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (!slot_images.is_allocated(image_id)) {
        return;
    }
    Image& image = slot_images[image_id];
    if (!image.backing || image.IsBindlessGpuRenderTarget()) {
        return;
    }
    for (const ImageViewId vid : image.backing->image_view_ids) {
        if (vid && slot_image_views.is_allocated(vid)) {
            slot_image_views[vid].PromoteBindlessFromGpuRt(image);
        }
    }
}

void TextureCache::DetachImageBindlessViewsLocked(Image& image) noexcept {
    for (const auto& b : image.backing_images) {
        for (const ImageViewId vid : b.image_view_ids) {
            if (vid && slot_image_views.is_allocated(vid)) {
                slot_image_views[vid].DetachBindlessEarly();
            }
        }
    }
}

void TextureCache::DemoteDirectImmutableLocked(ImageId image_id, Image& image) noexcept {
    if (False(image.flags & ImageFlagBits::DirectImmutable)) {
        return;
    }
    UntrackImage(image_id);
    image.flags &= ~(ImageFlagBits::DirectImmutable | ImageFlagBits::NoGuestBacking |
                     ImageFlagBits::CpuUploadedTex);
    image.flags |= ImageFlagBits::GpuModified;
    DetachImageBindlessViewsLocked(image);
    if (const auto it = direct_assets_by_addr.find(image.info.guest_address);
        it != direct_assets_by_addr.end() && (!image_id || it->second == image_id)) {
        direct_assets_by_addr.erase(it);
    }
    DirectTextures::BumpImmutableRoEpoch();
}

void TextureCache::DemoteDirectImmutable(ImageId image_id) {
    if (!image_id) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (!slot_images.is_allocated(image_id)) {
        return;
    }
    DemoteDirectImmutableLocked(image_id, slot_images[image_id]);
}

void TextureCache::ProcessDirectTextureEvents(Core::MemoryManager* memory) {
    if (!DirectTextures::HasPendingEvents()) {
        return;
    }
    static thread_local std::vector<DirectTextures::Event> events;
    DirectTextures::DrainEvents(events);
    if (events.empty()) {
        return;
    }

    u64 uploaded_bytes_since_flush = 0;
    bool needs_barrier_flush = false;
    std::unique_lock lock{mutex};

    for (const auto& ev : events) {
        if (ev.kind == DirectTextures::EventKind::RetireRange) {
            if (ev.addr == 0 || ev.byte_size == 0) {
                continue;
            }
            // Erase stale cached T# descriptors for the retired guest range BEFORE FreeImage
            // triggers Bindless unregistration, preventing ghost-texture resurrection from freed
            // CGGpuFreeListAllocatorGnm blocks.
            Vulkan::BindlessRegistry::NoteGuestTextureRangeRetiredGlobal(ev.addr, ev.byte_size);
            ImageIds stale;
            ForEachImageInRegion(ev.addr, static_cast<size_t>(ev.byte_size),
                                 [&](ImageId id, Image& img) {
                                     if (!img.binding.is_bound && !img.binding.is_target) {
                                         stale.push_back(id);
                                     } else {
                                         DemoteDirectImmutableLocked(id, img);
                                     }
                                 });
            for (const ImageId id : stale) {
                FreeImage(id);
            }
            continue;
        }

        Gcn::Image tsharp{};
        std::memcpy(&tsharp, ev.tsharp.data(), sizeof(tsharp));
        reinterpret_cast<u32*>(&tsharp)[7] = 0u;
        if (!tsharp.Valid() || tsharp.Address() == 0 || tsharp.IsMsaa()) {
            continue;
        }
        const auto valid_swizzle = [](u64 sel) {
            return sel <= u64(Gcn::CompSwizzle::Alpha) && sel != 2 && sel != 3;
        };
        if (!valid_swizzle(tsharp.dst_sel_x) || !valid_swizzle(tsharp.dst_sel_y) ||
            !valid_swizzle(tsharp.dst_sel_z) || !valid_swizzle(tsharp.dst_sel_w)) {
            continue;
        }
        if (Vulkan::GcnToVk::TrySurfaceFormat(tsharp.GetDataFmt(), tsharp.GetNumberFmt()) ==
            vk::Format::eUndefined) {
            continue;
        }

        Shader::ImageResource res{};
        res.is_array = (tsharp.GetType() == Gcn::ImageType::Color1DArray ||
                        tsharp.GetType() == Gcn::ImageType::Color2DArray || tsharp.IsCube());
        ImageDesc desc{tsharp, res};
        if (desc.info.guest_address == 0 || desc.info.guest_size == 0) {
            continue;
        }
        if (memory && !memory->IsValidGpuMapping(desc.info.guest_address, desc.info.guest_size)) {
            continue;
        }

        const size_t clear_span = std::max<size_t>(desc.info.guest_size, ev.alloc_byte_size);
        ImageIds overlapping;
        ForEachImageInRegion(desc.info.guest_address, clear_span, [&](ImageId id, Image& img) {
            if (!img.binding.is_bound && !img.binding.is_target) {
                overlapping.push_back(id);
            } else {
                DemoteDirectImmutableLocked(id, img);
            }
        });
        for (const ImageId id : overlapping) {
            FreeImage(id);
        }

        buffer_cache.NotePreciseUpload(desc.info.guest_address, desc.info.guest_size);

        const ImageId image_id = InsertImage(desc.info);
        Image& image = slot_images[image_id];
        image.usage.texture = 1u;
        image.tick_accessed_last = CurrentTick();
        RefreshImage(image);

        constexpr auto ShaderStages = vk::PipelineStageFlagBits2::eAllGraphics |
                                      vk::PipelineStageFlagBits2::eComputeShader;
        if (runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal, ShaderStages,
                            vk::AccessFlagBits2::eShaderRead)) {
            needs_barrier_flush = true;
        }
        (void)image.FindView(desc.view_info);

        if (ev.is_immutable) {
            image.flags |= ImageFlagBits::DirectImmutable;
            direct_assets_by_addr[desc.info.guest_address] = image_id;
        }
        TrackImage(image_id);
        TouchImage(image);

        uploaded_bytes_since_flush += desc.info.guest_size;
        if (uploaded_bytes_since_flush >= (32ull << 20)) {
            if (needs_barrier_flush) {
                runtime.FlushBarriers();
                needs_barrier_flush = false;
            }
            uploaded_bytes_since_flush = 0;
            lock.unlock();
            scheduler.Flush();
            lock.lock();
        }
    }

    if (needs_barrier_flush) {
        runtime.FlushBarriers();
    }
}

bool TextureCache::SyncTextureQualityLive(Core::MemoryManager* memory) {
    ++tq_submit_counter;
    while (!retired_tq_batches.empty() &&
           tq_submit_counter >= retired_tq_batches.front().retire_after_submit) {
        auto batch = std::make_unique<RetiredTqBatch>(std::move(retired_tq_batches.front()));
        retired_tq_batches.pop_front();
        for (const ImageViewId vid : batch->view_ids) {
            if (slot_image_views.is_allocated(vid)) {
                slot_image_views[vid].DetachBindlessEarly();
            }
        }
        scheduler.DeferOperation([this, batch = std::move(batch)]() mutable {
            for (const u64 old_uid : batch->uids) {
                NotifyImageDeleted(old_uid);
            }
            for (const ImageViewId vid : batch->view_ids) {
                if (slot_image_views.is_allocated(vid)) {
                    slot_image_views.erase(vid);
                }
            }
            batch->images.clear();
        });
    }

    const int cur_tq =
        std::clamp(BbSettings::Get().texture_quality.load(std::memory_order_relaxed), 0, 3);
    const int cur_sq =
        std::clamp(BbSettings::Get().shadow_quality.load(std::memory_order_relaxed), 0, 4);
    const bool tq_changed = (cur_tq != last_applied_tq);
    const bool sq_changed = (cur_sq != last_applied_sq);
    if (!tq_changed && !sq_changed) {
        return false;
    }

    bool any_rebuilt = false;

    if (sq_changed) {
        const int old_sq = last_applied_sq;
        last_applied_sq = cur_sq;
        const u32 max_dim =
            std::min(instance.GetMaxFramebufferWidth(), instance.GetMaxFramebufferHeight());
        const u32 desired_ext = Image::ComputeDesiredCsmExtent(cur_sq, max_dim);

        DirectTextures::BumpImmutableRoEpoch();
        RetiredTqBatch csm_retired{};
        csm_retired.retire_after_submit = tq_submit_counter + 4u;
        u32 csm_count = 0;
        u32 prev_ext = 0;
        u64 old_csm_bytes = 0;
        u64 new_csm_bytes = 0;

        {
            std::scoped_lock lock{mutex};
            std::vector<ImageId> csm_ids;
            lru_cache.ForEachItemBelow(0x7fffffffffffffffull, [&](ImageId id) {
                if (!slot_images.is_allocated(id)) {
                    return;
                }
                const Image& img = slot_images[id];
                if (True(img.flags & ImageFlagBits::Registered) &&
                    Image::IsCsmShadowAtlas(img.info) && img.backing &&
                    img.backing_images.size() == 1u &&
                    img.backing->image.image_ci.extent.width != desired_ext) {
                    csm_ids.push_back(id);
                }
            });

            constexpr auto ShaderStages = vk::PipelineStageFlagBits2::eAllGraphics |
                                          vk::PipelineStageFlagBits2::eComputeShader;
            bool need_flush = false;
            for (const ImageId id : csm_ids) {
                if (!slot_images.is_allocated(id)) {
                    continue;
                }
                Image& img = slot_images[id];
                prev_ext = img.backing->image.image_ci.extent.width;
                vk::ImageCreateInfo new_ci = img.backing->image.image_ci;
                new_ci.extent = vk::Extent3D{desired_ext, desired_ext, 1u};

                old_csm_bytes += img.backing->image.size_bytes;
                csm_retired.images.push_back(std::move(img.backing->image));
                for (const ImageViewId vid : img.backing->image_view_ids) {
                    if (slot_image_views.is_allocated(vid)) {
                        slot_image_views[vid].DetachBindlessEarly();
                    }
                    csm_retired.view_ids.push_back(vid);
                }
                img.backing->image_view_infos.clear();
                img.backing->image_view_ids.clear();
                img.backing->last_view = 0;
                img.backing->state = {};
                img.backing->subresource_states.clear();
                img.backing->settled = false;

                csm_retired.uids.push_back(img.image_uid);
                img.image_uid = Image::NextUid();
                img.backing->image = HostImage{instance.GetDevice(), instance.GetAllocator()};
                img.backing->image.Create(new_ci);
                Vulkan::SetObjectName(instance.GetDevice(), img.GetImage(),
                                      "csm_atlas {}x{} {} {:#x}", desired_ext, desired_ext,
                                      vk::to_string(img.info.pixel_format),
                                      img.info.guest_address);
                new_csm_bytes += img.backing->image.size_bytes;

                runtime.ClearDepthStencilImage(&img, SubresourceRange{{0, 0}, img.info.resources},
                                               vk::ImageAspectFlagBits::eDepth,
                                               vk::ClearDepthStencilValue{1.0f, 0u});
                img.flags &= ~ImageFlagBits::Dirty;
                if (runtime.Transit(&img, vk::ImageLayout::eShaderReadOnlyOptimal, ShaderStages,
                                    vk::AccessFlagBits2::eShaderRead)) {
                    need_flush = true;
                }
                ++csm_count;
            }
            if (need_flush) {
                runtime.FlushBarriers();
            }
            if (csm_count > 0u) {
                found_images.fill({});
                ++registry_generation;
                DirectTextures::BumpImmutableRoEpoch();
            }
        }

        if (!csm_retired.images.empty() || !csm_retired.view_ids.empty()) {
            retired_tq_batches.push_back(std::move(csm_retired));
            scheduler.Flush();
        }
        if (csm_count > 0u) {
            any_rebuilt = true;
            std::printf("[ShadowQuality] Live CSM atlas rebuild (SQ %d -> %d): %ux%u -> %ux%u "
                        "(%.1f -> %.1f MiB)\n",
                        old_sq, cur_sq, prev_ext, prev_ext, desired_ext, desired_ext,
                        double(old_csm_bytes) / (1024.0 * 1024.0),
                        double(new_csm_bytes) / (1024.0 * 1024.0));
        }
        if (!tq_changed) {
            return any_rebuilt;
        }
    }

    const int old_tq = last_applied_tq;
    last_applied_tq = cur_tq;
    const auto t0 = std::chrono::steady_clock::now();

    // Immediately invalidate MT/fast SRV caches so GXWorker threads stop binding old views.
    DirectTextures::BumpImmutableRoEpoch();
    // Flip ping-pong world BC VMA pool so all newly sized textures pack cleanly into the new pool
    // while the previous pool empties to 0 bytes after retirement and calls vkFreeMemory back to OS.
    instance.SwapWorldBcPool();
    const VmaPool target_pool = instance.GetActiveWorldBcPool();

    RetiredTqBatch retired{};
    retired.retire_after_submit = tq_submit_counter + 4u;

    u64 old_bytes = 0;
    u64 new_bytes = 0;
    u32 rebuilt_count = 0;
    u64 uploaded_bytes_since_flush = 0;
    bool needs_barrier_flush = false;

    std::vector<ImageId> candidates;
    {
        std::unique_lock lock{mutex};
        lru_cache.ForEachItemBelow(0x7fffffffffffffffull, [&](ImageId id) {
            if (!slot_images.is_allocated(id)) {
                return;
            }
            const Image& img = slot_images[id];
            if (False(img.flags & ImageFlagBits::Registered) ||
                True(img.flags & (ImageFlagBits::GpuModified | ImageFlagBits::GpuDirty |
                                  ImageFlagBits::NoGuestBacking)) ||
                img.binding.is_bound || img.binding.is_target || !img.backing ||
                img.backing_images.size() != 1u || img.info.guest_address == 0 ||
                img.info.guest_size == 0) {
                return;
            }
            if (Image::ComputeDesiredHostMipOffset(img.info, cur_tq) != img.host_mip_offset) {
                candidates.push_back(id);
            }
        });

        constexpr auto ShaderStages = vk::PipelineStageFlagBits2::eAllGraphics |
                                      vk::PipelineStageFlagBits2::eComputeShader;

        for (const ImageId id : candidates) {
            if (!slot_images.is_allocated(id)) {
                continue;
            }
            Image& img = slot_images[id];
            if (False(img.flags & ImageFlagBits::Registered) ||
                True(img.flags & (ImageFlagBits::GpuModified | ImageFlagBits::GpuDirty |
                                  ImageFlagBits::NoGuestBacking)) ||
                img.binding.is_bound || img.binding.is_target || !img.backing ||
                img.backing_images.size() != 1u) {
                continue;
            }
            const u8 desired = Image::ComputeDesiredHostMipOffset(img.info, cur_tq);
            if (img.host_mip_offset == desired) {
                continue;
            }
            if (memory && !memory->IsValidGpuMapping(img.info.guest_address, img.info.guest_size)) {
                continue;
            }

            const bool was_ro =
                img.backing->state.layout == vk::ImageLayout::eShaderReadOnlyOptimal ||
                True(img.flags & ImageFlagBits::DirectImmutable);
            vk::ImageCreateInfo new_ci = img.backing->image.image_ci;
            const u32 host_w = std::max(img.info.size.width >> desired, 1u);
            const u32 host_h = std::max(img.info.size.height >> desired, 1u);
            const u32 host_levels =
                img.info.resources.levels > desired ? (img.info.resources.levels - desired) : 1u;
            new_ci.extent = vk::Extent3D{host_w, host_h, img.info.size.depth};
            new_ci.mipLevels = host_levels;

            old_bytes += img.backing->image.size_bytes;
            retired.images.push_back(std::move(img.backing->image));
            for (const ImageViewId vid : img.backing->image_view_ids) {
                if (slot_image_views.is_allocated(vid)) {
                    slot_image_views[vid].DetachBindlessEarly();
                }
                retired.view_ids.push_back(vid);
            }
            img.backing->image_view_infos.clear();
            img.backing->image_view_ids.clear();
            img.backing->last_view = 0;
            img.backing->state = {};
            img.backing->subresource_states.clear();
            img.backing->settled = false;

            img.host_mip_offset = desired;
            retired.uids.push_back(img.image_uid);
            img.image_uid = Image::NextUid();
            img.backing->image = HostImage{instance.GetDevice(), instance.GetAllocator()};
            img.backing->image.Create(new_ci, target_pool);
            Vulkan::SetObjectName(instance.GetDevice(), img.GetImage(),
                                  "image {}x{}x{} {} {} {:#x}+{:#x} L{} M{}(+{}) S{}", host_w,
                                  host_h, img.info.size.depth, Gcn::NameOf(img.info.tile_mode),
                                  vk::to_string(img.info.pixel_format), img.info.guest_address,
                                  img.info.guest_size, img.info.resources.layers, host_levels,
                                  u32(desired), img.info.num_samples);
            new_bytes += img.backing->image.size_bytes;

            img.flags |= ImageFlagBits::CpuDirty;
            RefreshImage(img);

            if (was_ro &&
                runtime.Transit(&img, vk::ImageLayout::eShaderReadOnlyOptimal, ShaderStages,
                                vk::AccessFlagBits2::eShaderRead)) {
                needs_barrier_flush = true;
            }
            ++rebuilt_count;
            uploaded_bytes_since_flush += img.info.guest_size;
            if (uploaded_bytes_since_flush >= (32ull << 20)) {
                if (needs_barrier_flush) {
                    runtime.FlushBarriers();
                    needs_barrier_flush = false;
                }
                uploaded_bytes_since_flush = 0;
                lock.unlock();
                scheduler.Flush();
                lock.lock();
            }
        }

        if (needs_barrier_flush) {
            runtime.FlushBarriers();
            needs_barrier_flush = false;
        }
        found_images.fill({});
        ++registry_generation;
        DirectTextures::BumpImmutableRoEpoch();
    }

    if (!retired.images.empty() || !retired.view_ids.empty()) {
        retired_tq_batches.push_back(std::move(retired));
        scheduler.Flush();
    }

    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const double old_mib = double(old_bytes) / (1024.0 * 1024.0);
    const double new_mib = double(new_bytes) / (1024.0 * 1024.0);
    std::printf("[TextureQuality] Live rebuild (TQ %d -> %d): %u images, host VRAM %.1f -> %.1f MiB "
                "(%+.1f MiB) in %.1f ms\n",
                old_tq, cur_tq, rebuilt_count, old_mib, new_mib, new_mib - old_mib, elapsed_ms);
    return true;
}

} // namespace VideoCore

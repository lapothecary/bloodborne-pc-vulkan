// SPDX-License-Identifier: GPL-2.0-or-later
// bbport textures: a guest image on the host: its Vulkan image (one per sample count it has been
// used with), its views, its layout and access state for barriers, and what the cache knows of
// it (dirty flags, the pages watched, when it was used).
#pragma once

#include <atomic>
#include <deque>
#include <optional>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "common/enum.h"
#include "common/incremental_id.h"
#include "common/types.h"
#include "textures/image_info.h"
#include "textures/image_view.h"
#include "vulkan/vk_common.h"

namespace Vulkan {
class Instance;
class Runtime;
} // namespace Vulkan

VK_DEFINE_HANDLE(VmaAllocation)
VK_DEFINE_HANDLE(VmaAllocator)
VK_DEFINE_HANDLE(VmaPool)

namespace VideoCore {

enum ImageFlagBits : u32 {
    Empty = 0,
    MaybeCpuDirty = 1 << 0, ///< a page under it was written; its hash tells whether it was
    CpuDirty = 1 << 1,      ///< the guest wrote it
    GpuDirty = 1 << 2,      ///< the GPU wrote its memory as a buffer (reupload from there)
    Dirty = MaybeCpuDirty | CpuDirty | GpuDirty,
    GpuModified = 1 << 3,     ///< the GPU wrote it as an image
    DirectImmutable = 1 << 4, ///< V3.2: immutable .tpf/.gnf asset in DEVICE_LOCAL VRAM (no page traps)
    SharedHotPage = 1 << 5,   ///< C1: small (<= 16 KiB) CPU-hot page texture checked once/tick via XXH3 (no page traps)
    Registered = 1 << 6,      ///< in the cache's page table
    Picked = 1 << 7,      ///< seen in the current region walk
    NoGuestBacking = 1 << 8,  ///< V3.2g: uploaded straight into VkImage without CPU-tiled dst_va (never GC-evict)
    CpuUploadedTex = 1 << 9,  ///< V3.2i: uploaded CPU->GPU via DirectUploadTextureSubresource as sampled tex (not a GPU RT)
};
DECLARE_ENUM_FLAG_OPERATORS(ImageFlagBits)

/// A Vulkan image with its memory (VMA).
class HostImage {
public:
    HostImage() = default;
    HostImage(vk::Device device_, VmaAllocator allocator_) : device{device_}, allocator{allocator_} {}
    ~HostImage();
    HostImage(const HostImage&) = delete;
    HostImage& operator=(const HostImage&) = delete;
    HostImage(HostImage&& other) noexcept;
    HostImage& operator=(HostImage&& other) noexcept;

    void Create(const vk::ImageCreateInfo& create_info, VmaPool pool = VK_NULL_HANDLE);
    void Destroy();

    operator vk::Image() const {
        return image;
    }
    explicit operator bool() const {
        return bool(image);
    }

    vk::Device device{};
    VmaAllocator allocator{};
    VmaAllocation allocation{};
    vk::Image image{};
    vk::ImageCreateInfo image_ci{};
    vk::DeviceSize size_bytes{};
};

struct Image {
    Image(const Vulkan::Instance& instance, Vulkan::Runtime& runtime,
          Common::SlotVector<ImageView>& slot_image_views, const ImageInfo& info);
    ~Image();
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    Image(Image&&) = default;
    Image& operator=(Image&&) = default;

    bool Overlaps(VAddr address, size_t size) const noexcept {
        return info.guest_address < address + size && address < info.guest_address + info.guest_size;
    }
    vk::Image GetImage() const {
        return backing->image.image;
    }
    vk::DeviceSize GetHostImageSize() const {
        return backing->image.size_bytes;
    }
    bool IsTracked() const {
        return track_addr != 0 && track_addr_end != 0;
    }
    /// Written by the GPU and not changed since by anything else.
    bool SafeToDownload() const {
        return True(flags & ImageFlagBits::GpuModified) && False(flags & ImageFlagBits::Dirty);
    }
    /// True iff this image is a genuine GPU-written render/depth/storage target (and NOT a
    /// CPU->GPU streamed sampled world texture uploaded via `DirectUploadTextureSubresource`).
    [[nodiscard]] bool IsBindlessGpuRenderTarget() const noexcept {
        return (usage.render_target != 0u) || (usage.storage != 0u) ||
               (usage.depth_target != 0u) || (binding.is_target != 0u) ||
               (True(flags & ImageFlagBits::GpuModified) &&
                False(flags & ImageFlagBits::CpuUploadedTex));
    }
    void AssociateDepth(ImageId id, u64 uid) {
        depth_id = id;
        depth_uid = uid;
    }
    void DisassociateDepth() {
        depth_id = {};
        depth_uid = {};
    }

    /// The view with `view_info` (created on first use). `ensure_guest_samples`: switches to the
    /// backing of the guest's sample count first.
    ImageView& FindView(const ImageViewInfo& view_info, bool ensure_guest_samples = true);

    /// Phase 4.1: Read-only thread-safe lookup of an already-created `VkImageView` for workers.
    /// Caller must hold `TextureCache::mutex`. Never mutates `last_view` or `slot_image_views`.
    [[nodiscard]] vk::ImageView TryFindExistingViewMt(const ImageViewInfo& view_info) const noexcept;

    using Barriers = boost::container::small_vector<vk::ImageMemoryBarrier2, 32>;
    /// The barriers that bring `range` (else the whole image) to `dst_layout`, `dst_mask` at
    /// `dst_stage`; the state is updated as if they ran.
    void GetBarriers(Barriers& out, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                     vk::PipelineStageFlags2 dst_stage,
                     std::optional<SubresourceRange> range = {});

    // Read by every binding of the image: together, ahead of the large ImageInfo.
    ImageFlagBits flags = ImageFlagBits::Dirty;
    struct Binding {
        u32 is_bound : 1;
        u32 is_target : 1;
        u32 needs_rebind : 1;
        u32 force_general : 1;
    } binding{};
    struct {
        u32 texture : 1;
        u32 storage : 1;
        u32 render_target : 1;
        u32 depth_target : 1;
        u32 vo_surface : 1;
    } usage{};
    bool scene_proxy = false; ///< SceneTargets holds a reduced-size proxy of it
    bool immutable_mips_zeroed = false; ///< Multi-mip DirectImmutable VkImage tail mips zero-initialized
    bool prompt_icon_checked = false; ///< IconOf already evaluated since last CpuDirty/GpuDirty/GPU copy
    u8 prompt_icon = 0;       ///< one of the game's key guide icons (BbPrompts::IconOf + 1)
    u8 prompt_atlas = 0;      ///< one of the HUD's icon atlases (BbPrompts::AtlasOf + 1)
    u32 prompt_upload = 0;    ///< the upload that gave it its bytes (ButtonPrompts::Atlas)
    /// Its memory may hold one of the key guide icons (32x32, one level, block-compressed): the
    /// bytes are checked once after upload or GPU/CPU modification until identified or ruled out.
    bool MaybePromptIcon() const {
        return prompt_icon == 0 && !prompt_icon_checked && info.size.width == 32 &&
               info.size.height == 32 && info.resources.levels == 1 &&
               info.resources.layers == 1 && info.props.is_block && info.guest_size >= 1024;
    }
    VAddr track_addr = 0;     ///< the pages watched: [track_addr, track_addr_end)
    VAddr track_addr_end = 0;
    VAddr guest_begin = 0; ///< info.guest_address
    VAddr guest_end = 0;   ///< its end
    u64 content_gen = 1;       ///< bumped on every GPU/CPU write for whole-image CopyElide
    u64 copied_from_uid = 0;   ///< source image_uid of last whole-image CopyImage (0 if mutated)
    u64 copied_from_gen = 0;   ///< source content_gen at last whole-image CopyImage
    void InvalidateCopySource() noexcept {
        ++content_gen;
        copied_from_uid = 0;
        copied_from_gen = 0;
    }
    struct BackingImage;
    BackingImage* backing{};
    struct MovableAtomicU64 {
        mutable std::atomic<u64> val{0};
        constexpr MovableAtomicU64() noexcept = default;
        MovableAtomicU64(const MovableAtomicU64&) = delete;
        MovableAtomicU64& operator=(const MovableAtomicU64&) = delete;
        MovableAtomicU64(MovableAtomicU64&& o) noexcept
            : val{o.val.load(std::memory_order_relaxed)} {}
        MovableAtomicU64& operator=(MovableAtomicU64&& o) noexcept {
            val.store(o.val.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }
        [[nodiscard]] u64 Load() const noexcept {
            return val.load(std::memory_order_relaxed);
        }
        void Store(u64 v) const noexcept {
            val.store(v, std::memory_order_relaxed);
        }
    };

    mutable u64 lru_touched_tick = ~0ull; ///< the GC tick of the last LRU touch
    u64 tick_accessed_last{};
    /// Phase 4.3d: Lock-free freshness stamps updated by `GXWorker:1..5` (and zero-touch Stage B
    /// fast paths) with read-before-write filtering (at most 1 write per tick across all workers).
    MovableAtomicU64 mt_last_access_tick{}; ///< scheduler `CurrentTick()` domain (`TicksBeforeRemoval`)
    MovableAtomicU64 mt_last_gc_tick{};     ///< `gc_tick` domain (`GarbageCollectImages` LRU)

    [[nodiscard]] u64 LastAccessTick() const noexcept {
        const u64 mt = mt_last_access_tick.Load();
        return tick_accessed_last >= mt ? tick_accessed_last : mt;
    }
    [[nodiscard]] u64 MtLastGcTick() const noexcept {
        return mt_last_gc_tick.Load();
    }
    void NoteMtAccess(u64 sched_tick, u64 gc_t) const noexcept {
        if (mt_last_access_tick.Load() < sched_tick) [[unlikely]] {
            mt_last_access_tick.Store(sched_tick);
        }
        if (mt_last_gc_tick.Load() < gc_t) [[unlikely]] {
            mt_last_gc_tick.Store(gc_t);
        }
    }
    u64 gpu_write_tick{}; ///< the scheduler tick of the last binding the GPU may write
    ImageId depth_id{};
    u64 depth_uid{};
    ImageId stencil_id{}; ///< V3.1: O(1) cached companion stencil image for D32_S8 targets
    u64 stencil_uid{};
    u64 image_uid{};

    ImageInfo info;
    Vulkan::Runtime* runtime;
    Common::SlotVector<ImageView>* slot_image_views;
    vk::ImageAspectFlags aspect_mask = vk::ImageAspectFlagBits::eColor;
    vk::SampleCountFlags supported_samples = vk::SampleCountFlagBits::e1;
    vk::ImageUsageFlags usage_flags;
    vk::FormatFeatureFlags2 format_features;

    struct State {
        vk::PipelineStageFlags2 pl_stage = vk::PipelineStageFlagBits2::eAllCommands;
        vk::AccessFlags2 access_mask = vk::AccessFlagBits2::eNone;
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;

        bool operator==(const State&) const = default;
    };
    /// Reads the tracked layout/stage/access of `(mip, layer)` without mutating state.
    [[nodiscard]] State GetSubresourceState(u32 mip, u32 layer) const noexcept;
    /// Updates the tracked layout/stage/access of `(mip, layer)` after an explicit QFOT barrier.
    void SetSubresourceState(u32 mip, u32 layer, const State& st);
    struct BackingImage {
        HostImage image;
        State state;
        /// Per level and layer once parts of it were transitioned on their own.
        std::vector<State> subresource_states;
        /// The range the last per-part transition set to `settled_state` (every part in it is in
        /// that state; nothing else changes the parts): the same read-only transition again is
        /// nothing to do without walking them (a cube array of 2048 faces bound for every draw).
        SubresourceRange settled_range{};
        State settled_state{};
        bool settled = false;
        boost::container::small_vector<ImageViewInfo, 4> image_view_infos;
        boost::container::small_vector<ImageViewId, 4> image_view_ids;
        u32 last_view = 0; ///< index of the view FindView returned last
        u32 num_samples;
        /// B2 (M1-3): Pending full-subresource clear deferred until the next render pass
        /// (consumed as VK_ATTACHMENT_LOAD_OP_CLEAR) or flushed automatically by Runtime::Transit.
        struct PendingClear {
            enum class Kind : u8 { None = 0, Color = 1, DepthStencil = 2 };
            Kind kind = Kind::None;
            u8 ds_aspect_mask = 0; ///< bit 0 = depth, bit 1 = stencil
            u16 base_level = 0;
            u16 base_layer = 0;
            u16 level_count = 0;
            u16 layer_count = 0;
            std::array<u32, 4> color{};
            float depth = 0.0f;
            u32 stencil = 0u;
        } pending_clear{};
        [[nodiscard]] bool HasPendingClear() const noexcept {
            return pending_clear.kind != PendingClear::Kind::None;
        }
    };
    std::deque<BackingImage> backing_images;
    boost::container::static_vector<u64, 16> mip_hashes{};
    u64 lru_id{};
    u64 hash{};
    u64 hot_check_tick = ~0ull;
    u8 hot_page_hits = 0;
    /// Physical mip-level offset dropped from host VkImage allocation (`0..3`) for Texture Quality
    /// VRAM savings while `info` preserves original guest dimensions/layout for TextureCache lookups.
    u8 host_mip_offset = 0;

    [[nodiscard]] u32 HostMipLevels() const noexcept {
        return info.resources.levels > host_mip_offset ? (info.resources.levels - host_mip_offset)
                                                       : 1u;
    }

    /// Returns true if `info` is a qualifying world 2D BC texture managed by Texture Quality.
    [[nodiscard]] static bool IsQualifyingWorldBc(const ImageInfo& info) noexcept;
    /// Computes physical mip levels to drop (`0..3`) for qualifying world 2D BC textures.
    [[nodiscard]] static u8 ComputeDesiredHostMipOffset(const ImageInfo& info, int tq) noexcept;
    /// Returns true if `info` is Bloodborne's 4-cascade 4096x4096 D32 Sun/Moon CSM shadow atlas.
    [[nodiscard]] static bool IsCsmShadowAtlas(const ImageInfo& info) noexcept;
    /// Computes physical CSM shadow atlas dimension (`4 / 2048 / 4096 / 8192`) for Shadow Quality.
    [[nodiscard]] static u32 ComputeDesiredCsmExtent(int sq, u32 max_dim = 8192u) noexcept;

    /// Allocates a fresh unique image identity when a backing VkImage is replaced in-place.
    [[nodiscard]] static u64 NextUid() noexcept {
        return next_uid.Next();
    }

private:
    static Common::IncrementalIdProvider<u64> next_uid;
};

} // namespace VideoCore

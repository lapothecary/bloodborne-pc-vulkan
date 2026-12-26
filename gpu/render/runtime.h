// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: transfers between buffers and images recorded on the draw scheduler, with the
// barriers they need. Buffer accesses since the last barrier are tracked by range (a transfer
// over a range written before, or writing one read before, flushes a barrier first); image
// layout changes are collected from the images' own state and flushed together.
#pragma once

#include <source_location>

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "buffers/buffer.h"
#include "common/types.h"
#include "textures/image.h"
#include "textures/types.h"
#include "vulkan/access_tracker.h"
#include "vulkan/staging_pool.h"

namespace VideoCore {
class ImageBlitter;
}

namespace Vulkan {

class GpuProfiler;
class Instance;
class Scheduler;
class SceneTargets;

class Runtime {
public:
    Runtime(const Instance& instance, Scheduler& scheduler);
    ~Runtime();

    Scheduler& GetScheduler() {
        return scheduler;
    }
    const Instance& GetInstance() const {
        return instance;
    }
    StagingBufferPool& GetStagingPool() {
        return staging_pool;
    }
    void TickFrame();

    /// The upscaler's scene targets: told about native accesses of the images they stand for.
    SceneTargets* scene_targets = nullptr;

    void CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                    std::span<const vk::BufferCopy> copies);
    void FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value);
    /// Copies from the game's memory itself (a guest memory chunk's buffer, written by the CPU)
    /// into `dst`: uploads without a CPU copy (BB_GUEST_IN_PLACE).
    void CopyFromGuestChunk(vk::Buffer src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferCopy> copies);
    /// `data` written into `dst` by the GPU in stream order (vkCmdUpdateBuffer pieces).
    void UpdateBuffer(const VideoCore::Buffer* dst, u64 offset, std::span<const u8> data);

    /// Queues `image`'s transition for an access (true if a barrier was added).
    bool Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                 vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                 std::optional<VideoCore::SubresourceRange> range = {},
                 std::source_location caller = std::source_location::current());

    /// BB_GPU_PROFILE: a profiler segment for a transfer of `image` while it lives; the
    /// segment it interrupted continues afterwards.
    class TransferMark {
    public:
        TransferMark(Runtime& runtime, const char* what, const VideoCore::Image& image);
        ~TransferMark();
        TransferMark(const TransferMark&) = delete;
        TransferMark& operator=(const TransferMark&) = delete;

    private:
        GpuProfiler* profiler = nullptr;
        u64 resume = 0;
    };

    void UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                     std::span<const vk::BufferImageCopy> copies);
    void CopyBufferToImageSubresource(VideoCore::Image* dst, const VideoCore::Buffer* src,
                                      const VideoCore::SubresourceRange& dst_range,
                                      const vk::BufferImageCopy& copy);
    void DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                       std::span<const vk::BufferImageCopy> copies);
    /// All common levels (and layers or depth slices) of `src` into `dst`.
    void CopyImage(VideoCore::Image* src, VideoCore::Image* dst);
    /// `src` (one level) into level `mip`, layer `slice` of `dst`.
    void CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice);
    /// Subresource region copy between two color images (1D/2D/3D/Array).
    void CopyImageSubresource(VideoCore::Image* src, VideoCore::Image* dst,
                              const VideoCore::SubresourceRange& src_range,
                              const VideoCore::SubresourceRange& dst_range,
                              const vk::ImageCopy& region);
    void CopyImageSubresources(VideoCore::Image* src, VideoCore::Image* dst,
                               std::span<const VideoCore::SubresourceRange> src_ranges,
                               std::span<const VideoCore::SubresourceRange> dst_ranges,
                               std::span<const vk::ImageCopy> regions);
    /// Between color and depth images (one of them may be multisampled depth).
    void CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst);
    void CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                          const VideoCore::SubresourceRange& range);
    void ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                      const VideoCore::SubresourceRange& src_range,
                      const VideoCore::SubresourceRange& dst_range);
    void ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                    const vk::ClearValue& value);
    void ZeroInitializeImage(VideoCore::Image* dst, std::optional<u32> skip_full_mip = std::nullopt);
    void ClearDepthStencilImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                                vk::ImageAspectFlags aspect,
                                const vk::ClearDepthStencilValue& value);
    /// Materializes any deferred lazy clear on `dst` into an immediate transfer clear.
    void FlushPendingClear(VideoCore::Image* dst);
    void ClearDepthStencilQuadrants(VideoCore::Image* dst, vk::ImageView depth_view,
                                    const VideoCore::SubresourceRange& range,
                                    vk::ImageAspectFlags aspect,
                                    const vk::ClearDepthStencilValue& value,
                                    u32 quadrant_mask);
    /// Sprint 3 (Zero-Copy Dual-Atlas CSM): Allocates/clears the 2048x2048 dynamic-only CSM depth
    /// atlas (`16 MiB` D32F, ~0.008 ms clear, ZERO vkCmdCopyImage) for Cascades 1..3 whose static
    /// MapPiece depth remains untouched in-place inside `live_csm`.
    bool BeginCsmDynamicFrame(VideoCore::Image* live_csm,
                              const vk::ClearDepthStencilValue& clear_val, u32 dyn_quad_mask,
                              u32 dyn_keep_mask = 0u);
    void ResetCsmDynamicFrame() noexcept;
    void SetCsmDynamicRedirect(bool enable);
    void TransitCsmDynamicForWrite();
    [[nodiscard]] bool IsCsmDynamicRedirectActive() const noexcept {
        return csm_dyn_atlas.redirect_active.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsCsmFarRedirectPossible() const noexcept {
        return csm_dyn_atlas.far_redirect_possible.load(std::memory_order_acquire);
    }
    [[nodiscard]] u64 CsmLiveGuestAddress() const noexcept {
        return csm_dyn_atlas.live_guest_address;
    }
    [[nodiscard]] vk::ImageView CsmDynamicAtlasView() const noexcept {
        return csm_dyn_atlas.view;
    }
    [[nodiscard]] u32 CsmDynamicAtlasWidth() const noexcept {
        return csm_dyn_atlas.width;
    }
    [[nodiscard]] u32 CsmDynamicAtlasHeight() const noexcept {
        return csm_dyn_atlas.height;
    }
    [[nodiscard]] u32 CsmDynamicActiveQuadMask() const noexcept {
        return csm_dyn_atlas.active_quad_mask;
    }
    void NoteCsmDynamicDraw() noexcept;
    static void NoteCsmDynamicOverlay() noexcept;
    [[nodiscard]] static u64 CsmDynamicTotalDraws() noexcept;
    [[nodiscard]] static u64 CsmDynamicTotalOverlays() noexcept;
    [[nodiscard]] bool CsmDynamicOverlayReady() const noexcept {
        return csm_dyn_atlas.sampled_ready && csm_dyn_atlas.draw_count > 0u &&
               csm_dyn_atlas.active_quad_mask != 0u && bool(csm_dyn_atlas.view);
    }
    [[nodiscard]] vk::Pipeline GetCsmDynamicOverlayPipeline(vk::PipelineLayout layout,
                                                            vk::Format color_format,
                                                            vk::Format depth_format,
                                                            vk::Format stencil_format);
    /// Native Vulkan 1.3 Smooth Normal-Offset CSM Shadow Pass (binds smooth G-Buffer normal at
    /// binding 6 alongside ps_f55643de's 6 bindings to eliminate low-poly Shadow Terminator waves).
    [[nodiscard]] vk::Pipeline GetCsmNormalShadowPipeline(vk::Format color_format,
                                                          vk::Format depth_format,
                                                          vk::Format stencil_format,
                                                          vk::PipelineLayout& out_layout);
    [[nodiscard]] static bool IsCsmStaticCacheLowVram() noexcept;

    /// Step C (Split Static/Dynamic Local Shadow Cubemaps): Per-slot 512/256/128 backing pool
    /// storing immutable static `<Map` + stationary `<Obj` linear depth (`R16G16Sfloat`) and
    /// hardware depth (`D32Sfloat`) so stationary lights replay only dynamic casters (`~3-6` draws).
    static constexpr u32 kMaxLocalShadowStaticSlots = 192u;
    static constexpr u32 kMaxLocalShadowFullSlots = 192u;
    struct LocalShadowGpuStats {
        u64 saves_ok;
        u64 saves_fail;
        u64 load_c_ok;
        u64 load_c_fail;
        u64 load_d_ok;
        u64 load_d_skip;
        u64 load_d_fail;
        u64 save_full_ok;
        u64 save_full_fail;
        u64 load_full_ok;
        u64 load_full_fail;
    };
    [[nodiscard]] static bool LocalShadowStaticCacheAllowed() noexcept;
    [[nodiscard]] static bool IsLocalShadowStaticCacheLowVram() noexcept;
    [[nodiscard]] static u32 LocalShadowStaticEpoch() noexcept;
    static void BumpLocalShadowStaticEpoch() noexcept;
    [[nodiscard]] static LocalShadowGpuStats GetLocalShadowGpuStats() noexcept;
    static void NoteLocalShadowGpuFail(u32 kind) noexcept; // 0=save, 1=load_c, 2=load_d, 3=save_full, 4=load_full, 5=load_d_skip
    bool SaveLocalShadowStaticFace(u32 slot_id, u32 dim, u64 cam_hash, VideoCore::Image* live_color,
                                   u32 color_layer, VideoCore::Image* live_depth, u32 depth_layer);
    bool LoadLocalShadowStaticColor(u32 slot_id, u32 dim, u64 cam_hash,
                                    VideoCore::Image* live_color, u32 color_layer);
    bool LoadLocalShadowStaticDepth(u32 slot_id, u32 dim, u64 cam_hash,
                                    VideoCore::Image* live_depth, u32 depth_layer, bool has_dyn);
    bool SaveLocalShadowFullFace(u32 slot_id, u32 dim, u64 cam_hash, VideoCore::Image* live_color,
                                 u32 color_layer);
    bool LoadLocalShadowFullColor(u32 slot_id, u32 dim, u64 cam_hash, VideoCore::Image* live_color,
                                  u32 color_layer);
    void RetireAllLocalShadowStaticSlots();

    /// Switches `image` to its backing with `num_samples` (made on first use), copying the
    /// contents over when `copy_backing`.
    void SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing = true);

    /// Records an access of [offset, offset + size) of `buffer` by commands just recorded.
    void AccessBuffer(const VideoCore::Buffer* buffer, u64 offset, u64 size,
                      vk::PipelineStageFlags2 stage, vk::AccessFlags2 access);
    /// Whether a barrier must come before reading (or with `check_read`, writing) the range.
    bool IsBufferAccessed(const VideoCore::Buffer* buffer, u64 offset, u64 size,
                          bool check_read = false);
    /// Whether a barrier must come before a paged binding (reads any buffer; with `check_read`, writes).
    bool IsGlobalAccessed(bool check_read = false);
    /// BB_LAYER_MEMORY: a shader reached memory through the page table (any buffer of the
    /// game's memory). A write there makes every later access wait for a barrier.
    void AccessGlobal(vk::PipelineStageFlags2 stage, vk::AccessFlags2 access);

    /// Records the queued barriers (memory and image layouts). When `include_graphics` is false
    /// and no image transitions / global writes / graphics WAR hazards are pending, scopes the
    /// memory barrier to Compute + Transfer + DrawIndirect and defers graphics stage visibility
    /// until the next graphics pass or submission boundary.
    void FlushBarriers(bool include_graphics = true);
    void FlushImageBarriers();
    [[nodiscard]] bool HasPendingBarriers() const noexcept {
        return bool(pending_writes) || bool(deferred_gfx_writes) || !image_barriers.empty();
    }
    [[nodiscard]] bool HasPendingComputeBarriers() const noexcept {
        return !image_barriers.empty();
    }

    /// Runs before this thread changes image state (layouts, pending image barriers): the
    /// rasterizer joins its texture binding helper there (BindHelper).
    void SetImageAccessHook(void (*hook)(void*), void* context) {
        image_access_hook = hook;
        image_access_context = context;
    }
    void BeforeImageAccess() {
        if (image_access_hook) {
            image_access_hook(image_access_context);
        }
    }

    /// Sprint 1: Optional fast-path hook invoked by `Transit()` ONLY while an AsyncComputeQueue
    /// wave holds exclusive ownership of one or more images (null in steady state = 0 overhead).
    using AsyncImageAcquireHook = void (*)(void*, VideoCore::Image*);
    void SetAsyncImageAcquireHook(AsyncImageAcquireHook hook, void* context) noexcept {
        async_acquire_hook = hook;
        async_acquire_context = context;
    }

private:
    /// Records the copies between two images in transfer layouts (after their transitions).
    void CopyImageRegions(VideoCore::Image* src, VideoCore::Image* dst,
                          std::span<const vk::ImageCopy> regions);
    /// Through a buffer, for depth <-> color copies without maintenance8.
    void CopyImageThroughBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                const VideoCore::Buffer* buffer, u64 offset);
    /// The transitions for a transfer from `src` into `dst`, flushed if any.
    void PrepareTransfer(VideoCore::Image* src, VideoCore::Image* dst,
                         vk::PipelineStageFlags2 stage, bool extra_flush = false);

    void (*image_access_hook)(void*) = nullptr;
    void* image_access_context = nullptr;
    AsyncImageAcquireHook async_acquire_hook = nullptr;
    void* async_acquire_context = nullptr;
    const Instance& instance;
    Scheduler& scheduler;
    std::unique_ptr<VideoCore::ImageBlitter> blitter;
    StagingBufferPool staging_pool;
    std::unique_ptr<VideoCore::Buffer> zero_clear_buffer;
    std::vector<std::unique_ptr<VideoCore::Buffer>> retired_zero_clear_buffers;
    struct CsmDynamicOverlayPipeEntry {
        vk::PipelineLayout layout{};
        vk::Format color_format = vk::Format::eUndefined;
        vk::Format depth_format = vk::Format::eUndefined;
        vk::Format stencil_format = vk::Format::eUndefined;
        vk::Pipeline pipeline{};
    };
    struct CsmDynamicAtlas {
        vk::Image image{};
        vk::ImageView view{};
        VmaAllocation allocation{};
        vk::DeviceSize size_bytes = 0;
        vk::Format format = vk::Format::eUndefined;
        u32 width = 0;
        u32 height = 0;
        vk::ImageAspectFlags aspect_mask{};
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        u64 live_guest_address = 0;
        u32 active_quad_mask = 0;
        u32 valid_quad_mask = 0;
        u32 draw_count = 0;
        std::atomic<bool> redirect_active{false};
        std::atomic<bool> far_redirect_possible{false};
        bool sampled_ready = false;
        vk::ShaderModule overlay_vs{};
        vk::ShaderModule overlay_fs{};
        std::array<CsmDynamicOverlayPipeEntry, 4> overlay_pipes{};
        u32 overlay_pipe_count = 0;
        vk::DescriptorSetLayout normal_dsl{};
        vk::PipelineLayout normal_layout{};
        vk::ShaderModule normal_fs{};
        std::array<CsmDynamicOverlayPipeEntry, 4> normal_pipes{};
        u32 normal_pipe_count = 0;
    };
    CsmDynamicAtlas csm_dyn_atlas{};
    void RetireCsmDynamicAtlas();
    struct LocalShadowStaticSlot {
        vk::Image color_image{};
        VmaAllocation color_alloc{};
        vk::DeviceSize color_bytes = 0;
        vk::Format color_format = vk::Format::eUndefined;
        vk::ImageLayout color_layout = vk::ImageLayout::eUndefined;
        vk::Image depth_image{};
        VmaAllocation depth_alloc{};
        vk::DeviceSize depth_bytes = 0;
        vk::Format depth_format = vk::Format::eUndefined;
        vk::ImageLayout depth_layout = vk::ImageLayout::eUndefined;
        u32 dim = 0;
        u64 cam_hash = 0;
        bool valid = false;
    };
    std::array<LocalShadowStaticSlot, kMaxLocalShadowStaticSlots> local_shadow_static_slots{};
    void RetireLocalShadowStaticSlot(u32 slot_id);
    struct LocalShadowFullSlot {
        vk::Image color_image{};
        VmaAllocation color_alloc{};
        vk::DeviceSize color_bytes = 0;
        vk::Format color_format = vk::Format::eUndefined;
        vk::ImageLayout color_layout = vk::ImageLayout::eUndefined;
        u32 dim = 0;
        u64 cam_hash = 0;
        bool valid = false;
    };
    std::array<LocalShadowFullSlot, kMaxLocalShadowFullSlots> local_shadow_full_slots{};
    void RetireLocalShadowFullSlot(u32 slot_id);
    AccessTracker accesses;
    VideoCore::Image::Barriers image_barriers;
    vk::PipelineStageFlags2 pending_stages{};       ///< of accesses since the last barrier
    vk::PipelineStageFlags2 pending_write_stages{}; ///< of write accesses since the last barrier
    vk::AccessFlags2 pending_writes{};              ///< their write accesses
    vk::PipelineStageFlags2 deferred_gfx_src_stages{}; ///< writes not yet visible to graphics stages
    vk::AccessFlags2 deferred_gfx_writes{};            ///< write access bits deferred for graphics
    bool pending_buffer_hazard = false;             ///< IsBufferAccessed matched since the last barrier
    bool pending_war_hazard = false;                ///< write-after-read matched since the last barrier
    bool global_write = false;                      ///< AccessGlobal wrote since the last barrier
};

} // namespace Vulkan

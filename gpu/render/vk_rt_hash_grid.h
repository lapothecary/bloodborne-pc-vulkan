// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3A (v1.3.9-beta): World-Space Multi-Scale Radiance Hash Grid (`VkRtRadianceHashGrid`).
//
// Persistent 3-tier camera-distance adaptive world-space radiance cache (`0.30 m / 1.00 m / 3.50 m`
// world-locked voxels, 4x4 octahedral normal binning, 262,144 open-addressed slots = 9.00 MiB VRAM):
//   - Seeded every frame from visible linear HDR (`rt_hash_grid_inject_screen.comp`, 1/4 res
//     rotating 4x4 sub-pixel pattern, ~0.03 ms) and in PT-3B from 360-deg 1st-bounce path-traced hits.
//   - Merged via temporal EMA & age-evicted (`rt_hash_grid_resolve.comp`, ~0.02 ms), auto-clearing
//     cleanly on teleports / map warps (`> 12 m` camera jump).
//   - Directly consumable by `rt_bvh_debug.comp` Mode 7 (`Radiance Hash Grid` X-Ray) and PT-3B
//     `VkPathTracerPass` (infinite multi-bounce GI & 360-deg off-screen glossy reflection hits).
//
// Invariants:
//   - Strictly `0.00 ms` GPU and `0 B` VRAM when inactive (`lazy` init + `gpu_timeline` reclaim).
//   - Strictly `0 OpImageFetch` across all shaders; core Vulkan 1.2/1.3 `uint32` atomics only.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>

#include "common/types.h"
#include "render/rt_hash_grid_types.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class Instance;
class PipelineCache;
class Runtime;
class Scheduler;
class VkRtAccelManager;

struct RtHashGridFrameInputs {
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView mat_view{};
    vk::ImageLayout mat_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    CameraMotion::SsrCameraSnapshot cam{};
    u32 max_ema_samples{kRtHashGridMaxEmaSamples};
    u32 max_age_frames{kRtHashGridMaxAgeFrames};
    float max_dist_m{128.0f};
};

class VkRtRadianceHashGrid {
public:
    VkRtRadianceHashGrid(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                         VkRtAccelManager& rt_accel, PipelineCache* pipeline_cache = nullptr);
    ~VkRtRadianceHashGrid();

    VkRtRadianceHashGrid(const VkRtRadianceHashGrid&) = delete;
    VkRtRadianceHashGrid& operator=(const VkRtRadianceHashGrid&) = delete;

    [[nodiscard]] bool IsHardwareSupported() const noexcept;

    /// True when the Radiance Hash Grid should allocate & execute this frame (Mode 7 debug view,
    /// `BB_RT_HASH_GRID=1`, or Path Tracing). Strictly false -> `0.00 ms` & `0 B` VRAM.
    [[nodiscard]] bool IsActiveThisFrame() const noexcept;

    /// Resets per-frame execution latches.
    void OnFrameStart() noexcept;

    /// Requests a full GPU hash-table wipe on the next Resolve (e.g. map warp / loading screen).
    void RequestClear() noexcept { force_clear_next_ = true; }

    /// Polls completed GPU timings/counters, drains deferred deletions, and reclaims 100% of VRAM
    /// when inactive.
    void ProcessFrameMaintenance();

    /// Retires all GPU hash tables, UBOs, and stats buffers via `gpu_timeline` (`0 B` VRAM).
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Seeds world-space radiance from linear HDR (`hdr_image` / `proxy_img`) at 1/4 res and runs
    /// temporal EMA Resolve + age eviction.
    [[nodiscard]] bool ExecuteScreenInject(VideoCore::Image* hdr_image, vk::ImageView hdr_view,
                                           const RtHashGridFrameInputs& in,
                                           vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                                           u32 proxy_h = 0u);

    /// Standalone Resolve/Decay pass (for PT-3B external hit injectors).
    [[nodiscard]] bool ExecuteResolveOnly(const CameraMotion::SsrCameraSnapshot& cam,
                                          u32 max_ema_samples = kRtHashGridMaxEmaSamples,
                                          u32 max_age_frames = kRtHashGridMaxAgeFrames,
                                          bool clear_all = false);

    /// Records the latest consumer submission tick so `ReleaseDisabledTargets(false)` never
    /// retires buffers still referenced by `rt_bvh_debug` or `VkPathTracerPass`.
    void NoteConsumerSubmitTick(u64 tick) noexcept {
        if (tick > last_submit_tick_) {
            last_submit_tick_ = tick;
        }
    }

    [[nodiscard]] bool ExecutedThisFrame() const noexcept { return ran_this_frame_; }
    [[nodiscard]] vk::Buffer ActiveKeysBuffer() const noexcept { return vk::Buffer{keys_buf_.handle}; }
    [[nodiscard]] vk::Buffer ActiveAccumBuffer() const noexcept { return vk::Buffer{accum_buf_.handle}; }
    [[nodiscard]] vk::Buffer ActiveResolvedBuffer() const noexcept { return vk::Buffer{resolved_buf_.handle}; }
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
    [[nodiscard]] static RtHashGridStatsSnapshot SnapshotStatsGlobal() noexcept;

    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 active_cells_f1{0u};
        u32 active_cells_f2{0u};
        u32 evicted_after_idle{0u};
        float sampled_red_r{0.0f};
        float sampled_red_g{0.0f};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    // Queries: 0..1 Inject, 2..3 Resolve
    static constexpr u32 kQueriesPerFrame = 4u;

    struct OwnedBuffer {
        VkBuffer handle{VK_NULL_HANDLE};
        VmaAllocation alloc{VK_NULL_HANDLE};
        u64 size_bytes{0u};
        void* mapped{nullptr};
        bool is_coherent{false};
    };

    struct OwnedImage {
        VideoCore::HostImage img{};
        vk::UniqueImageView view{};
        vk::ImageLayout layout{vk::ImageLayout::eUndefined};
        u64 size_bytes{0u};
    };

    struct DeferredItem {
        u64 retire_tick{0u};
        OwnedBuffer buffer{};
        OwnedImage image{};
    };

    struct FrameRingSlot {
        OwnedBuffer ubo{};
        OwnedBuffer stats_buf{};
        vk::DescriptorSet inject_set0{VK_NULL_HANDLE};
        vk::DescriptorSet resolve_set0{VK_NULL_HANDLE};
        vk::UniqueQueryPool timing_pool{};
        u64 last_used_tick{0u};
        bool timing_pending{false};
    };

    bool EnsureInitialized();
    bool EnsurePipelines();
    bool EnsureTables();
    bool EnsureDummyImage();

    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                const char* debug_name, bool host_visible);
    [[nodiscard]] OwnedImage CreateOwnedImage(u32 width, u32 height, vk::Format fmt,
                                              const char* debug_name);
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void DestroyOwnedImageNow(OwnedImage& im) noexcept;
    void RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b);
    void RetireImageDeferred(u64 retire_tick, OwnedImage& im);
    void DrainDeferredDeletions(bool force_all);
    void PollCompletedTimings();
    void PublishStats() const noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    VkRtAccelManager& rt_accel_;
    PipelineCache* pipeline_cache_{nullptr};

    bool hw_supported_{false};
    bool initialized_{false};
    bool pipes_ready_{false};
    bool init_failed_{false};
    bool was_active_{false};
    bool ran_this_frame_{false};
    bool tables_primed_{false};
    bool force_clear_next_{false};
    double timestamp_period_ns_{1.0};

    vk::UniqueSampler samp_point_;
    vk::UniqueDescriptorSetLayout inject_set0_dsl_;
    vk::UniqueDescriptorSetLayout resolve_set0_dsl_;
    vk::UniqueDescriptorPool desc_pool_;
    vk::UniquePipelineLayout inject_pipe_layout_;
    vk::UniquePipelineLayout resolve_pipe_layout_;
    vk::UniquePipeline inject_pipe_;
    vk::UniquePipeline resolve_pipe_;

    OwnedImage dummy_rgba_img_{};

    std::array<FrameRingSlot, kFramesInFlight> ring_{};
    u32 ring_cursor_{0u};

    // DeviceLocal Hash Tables (`9.00 MiB` total when active, `0 B` when Off)
    OwnedBuffer keys_buf_{};
    OwnedBuffer accum_buf_{};
    OwnedBuffer resolved_buf_{};

    std::array<float, 3> prev_cam_pos_{0.0f, 0.0f, 0.0f};
    bool has_prev_cam_{false};
    u32 frame_idx_{0u};
    u64 last_submit_tick_{0u};
    u64 total_vram_bytes_{0u};

    std::deque<DeferredItem> deferred_;
    RtHashGridStatsSnapshot stats_{};
};

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): GPU Clustered Light Culling (Forward+ 3D Light Grid) — Compute Pass & Audit.
//
// Phase A (Step 2.1):
//   - Captures 100% of main-scene (`passId == 0x3e`, primary non-child view) finalized local lights
//     from CPU 1 via `PublishClusteredLightSnapshotGlobal` (unconditionally after PS4 shadow
//     allocation, regardless of Dynamic Shadows mode).
//   - Dispatches `cluster_light_cull.comp` once per main-scene frame right before the 2-MRT HDR
//     `LightAcc` pass (`54 x 64 = 3,456` clusters = `16 x 9 x 24` logarithmic Z-slices) into a
//     4-slot frame-in-flight ring with zero-stall `scheduler.IsFree()` readback.
//   - Strictly uses Set 0 compute push descriptors only (never touches Set 1 Character MV or
//     Set 2 Bindless). Default `BB_GPU_CLUSTERED_LIGHTS=0` (Off) allocates 0 B VRAM / 0.000 ms CPU.
//   - Step 2.1 performs ZERO legacy draw replacements and ZERO visual changes.
#pragma once

#include <array>
#include <memory>
#include <vector>

#include "buffers/buffer.h"
#include "common/types.h"
#include "render/clustered_light_types.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

/// CPU-1 captured main-scene local light snapshot pushed once per frame (`passId == 0x3e`).
struct ClusteredLightCpuSnapshot {
    u64 seq{0u};
    std::array<float, 16> view_mat{};
    std::array<float, 16> proj_mat{};
    std::array<float, 16> inv_view_mat{};
    float fov_y{0.0f};
    float cam_near{0.1f};
    float cam_far{3000.0f};
    u32 cam_width{0u};
    u32 cam_height{0u};

    u32 raw_input_count{0u};
    u32 count_unsh_pt_phys{0u};
    u32 count_unsh_pt_leg{0u};
    u32 count_sh_pt_phys{0u};
    u32 count_sh_pt_leg{0u};
    u32 count_unsh_spot{0u};
    u32 count_sh_spot{0u};
    u32 count_line{0u};
    u32 count_muted{0u};
    u32 count_skipped{0u};
    u32 count_truncated{0u};

    std::vector<GpuClusteredLight> lights;
};

/// Fast atomic check for CPU-1 guest hooks (~1 ns when `BB_GPU_CLUSTERED_LIGHTS=0`).
[[nodiscard]] bool ClusteredLightsEnabledGlobal() noexcept;

/// Thread-safe CPU-1 -> CPU-3 snapshot handoff (bounded 4-slot FIFO, overwrites oldest on overflow).
void PublishClusteredLightSnapshotGlobal(ClusteredLightCpuSnapshot&& snapshot);

/// Legacy `LightAcc` Vulkan draw categories observed on CPU 3 for same-frame audit cross-checking.
enum class LegacyLightAccCategory : u8 {
    DirOrIbl = 0,
    UnshadowedPoint = 1,
    ShadowedPoint = 2,
    UnshadowedSpot = 3,
    ShadowedSpot = 4,
    Line = 5,
    Other = 6,
};

[[nodiscard]] LegacyLightAccCategory ClassifyLegacyLightAccPsHash(u64 ps_hash) noexcept;

struct ClusteredLightPassStats {
    u64 frames_culled{0u};
    u64 readbacks_completed{0u};
    u64 ring_waits{0u};
    u64 snap_misses{0u};
    u64 total_overflow_events{0u};
    u32 peak_lights_per_cluster{0u};
    u32 last_light_count{0u};
    u32 last_non_empty_clusters{0u};
    u32 last_indices_written{0u};
};

class VkClusteredLightPass {
public:
    VkClusteredLightPass(const Instance& instance, Scheduler& scheduler);
    ~VkClusteredLightPass();

    VkClusteredLightPass(const VkClusteredLightPass&) = delete;
    VkClusteredLightPass& operator=(const VkClusteredLightPass&) = delete;

    [[nodiscard]] bool IsEnabled() const noexcept {
        return mode_ != ClusteredLightsMode::Off;
    }

    [[nodiscard]] ClusteredLightsMode Mode() const noexcept {
        return mode_;
    }

    [[nodiscard]] bool DispatchedThisFrame() const noexcept {
        return dispatched_this_frame_;
    }

    /// Resets per-frame latch and archives the previous frame's legacy `LightAcc` draw counters.
    void OnFrameStart() noexcept;

    /// Records a legacy 2-MRT HDR `LightAcc` Vulkan draw for audit correlation (no-op when Off).
    void NoteLegacyLightAccDraw(u64 ps_hash) noexcept;

    /// Runs `cluster_light_cull.comp` once per main-scene frame before the first 2-MRT HDR
    /// `LightAcc` draw. Returns `true` iff compute commands were recorded (which ends any active
    /// render pass via `scheduler.EndRendering()`).
    [[nodiscard]] bool ExecuteCull(u32 target_w, u32 target_h);

    /// Read-only GPU buffer accessors for Step 2.2 clustered shading & v1.3.9 Froxel Fog / RT.
    [[nodiscard]] vk::Buffer ActiveLightsBuffer() const noexcept;
    [[nodiscard]] vk::Buffer ActiveGridBuffer() const noexcept;
    [[nodiscard]] vk::Buffer ActiveIndicesBuffer() const noexcept;
    [[nodiscard]] u32 ActiveLightCount() const noexcept {
        return active_light_count_;
    }
    [[nodiscard]] ClusterDepthParams ActiveDepthParams() const noexcept {
        return active_depth_params_;
    }
    [[nodiscard]] ClusteredLightPassStats Stats() const noexcept {
        return stats_;
    }

private:
    struct RingSlot {
        std::unique_ptr<VideoCore::Buffer> lights_buf;
        std::unique_ptr<VideoCore::Buffer> grid_buf;
        std::unique_ptr<VideoCore::Buffer> indices_buf;
        std::unique_ptr<VideoCore::Buffer> stats_buf;
        u64 last_used_tick{0u};
        bool pending_readback{false};
        u32 uploaded_light_count{0u};
        u32 target_w{0u};
        u32 target_h{0u};
    };

    struct LegacyDrawCounters {
        u32 dir_ibl{0u};
        u32 unsh_pt{0u};
        u32 sh_pt{0u};
        u32 unsh_spot{0u};
        u32 sh_spot{0u};
        u32 line{0u};
        u32 other{0u};
    };

    struct PeriodicAccum {
        u64 frames{0u};
        u64 readbacks{0u};
        u64 lights_total{0u};
        u64 unsh_pt_phys{0u};
        u64 unsh_pt_leg{0u};
        u64 sh_pt_phys{0u};
        u64 sh_pt_leg{0u};
        u64 unsh_spot{0u};
        u64 sh_spot{0u};
        u64 line{0u};
        u64 muted{0u};
        u64 skipped{0u};
        u64 truncated{0u};
        u64 non_empty_clusters{0u};
        u64 indices_written{0u};
        u64 overflow_count{0u};
        u64 clamped_clusters{0u};
        u32 peak_max_per_cluster{0u};
        u64 legacy_dir_ibl{0u};
        u64 legacy_unsh_pt{0u};
        u64 legacy_sh_pt{0u};
        u64 legacy_spot{0u};
        u64 legacy_line{0u};
        u64 legacy_other{0u};
        u64 legacy_frames{0u};
    };

    bool EnsureGpuResources();
    void DrainCompletedReadbacks(bool force_all = false);
    void MaybeLogOneShotAudit(const ClusteredLightCpuSnapshot& snap,
                              const GpuClusterCullPushConstants& pc,
                              u32 target_w, u32 target_h);
    void MaybeLogPeriodicStats();
    void LogSummary(const char* reason);

    const Instance& instance;
    Scheduler& scheduler;

    ClusteredLightsMode mode_{ClusteredLightsMode::Off};
    ClusteredLightPoolProfile pool_{};
    bool gpu_ready_{false};
    bool gpu_init_failed_{false};
    bool dispatched_this_frame_{false};
    bool one_shot_audit_logged_{false};
    bool one_shot_rb_audit_pending_{false};

    vk::UniqueDescriptorSetLayout cull_dsl_;
    vk::UniquePipelineLayout cull_pipe_layout_;
    vk::UniquePipeline cull_pipeline_;
    std::array<RingSlot, kClusteredLightFramesInFlight> ring_{};
    u32 ring_cursor_{0u};
    u32 active_ring_slot_{0u};
    u32 active_light_count_{0u};
    ClusterDepthParams active_depth_params_{};

    ClusteredLightCpuSnapshot last_snapshot_{};
    bool has_last_snapshot_{false};

    LegacyDrawCounters cur_frame_legacy_{};
    bool cur_frame_saw_legacy_{false};

    ClusteredLightPassStats stats_{};
    PeriodicAccum periodic_{};
    u64 last_periodic_log_ns_{0u};
};

} // namespace Vulkan

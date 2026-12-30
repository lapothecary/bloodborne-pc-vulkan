// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): GPU Clustered Light Culling (Forward+ 3D Light Grid) & Single-Pass Deferred
// Point/Spot Lighting (Phase A + Phase B).
//
// Phase A (Step 2.1):
//   - Captures 100% of main-scene (`passId == 0x3e`, primary non-child view) finalized local lights
//     from CPU 1 via `PublishClusteredLightSnapshotGlobal` (unconditionally after PS4 shadow
//     allocation, regardless of Dynamic Shadows mode).
//   - Dispatches `cluster_light_cull.comp` once per main-scene frame right before the 2-MRT HDR
//     `LightAcc` pass (`54 x 64 = 3,456` clusters = `16 x 9 x 24` logarithmic Z-slices) into a
//     4-slot frame-in-flight ring with `DeviceLocal` stats + throttled zero-stall readback.
//
// Phase B (Step 2.2):
//   - Packs unshadowed lights deterministically first (`0 .. unsh_light_count - 1`) followed by
//     shadowed lights (`unsh_light_count .. total - 1`) plus a `64 B` `GpuClusteredSpotProj`
//     sidecar (`ViewToSpotProj` 4x4) for bit-exact `SpotPhysical` & `SpotLegacy` projection.
//   - Executes `clustered_lights_shade.{vert,frag}` inside `ps_3fe9e964`'s open 2-MRT HDR
//     RenderPass (additive `ONE + ONE`, strictly Set 0 push descriptors — never touches Set 1
//     Character MV or Set 2 Bindless).
//   - Safely compacts unshadowed buckets (`0x65, 0x6a, 0x67, 0x6c`) on CPU 1 when active & healthy
//     (verified 100% safe via `eboot.bin` `0x22a5ccd..0x22a6050` & `0xea4410` `count == 0` guard),
//     plus a CPU-3 skip guard on warm-up/toggle transition frames and instant seamless fallback on
//     `Force Legacy`, overflow, truncation, or `snap_miss`.
#pragma once

#include <array>
#include <memory>
#include <vector>

#include "buffers/buffer.h"
#include "common/types.h"
#include "render/clustered_light_types.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class PipelineCache;
class Scheduler;

/// CPU-1 captured main-scene local light snapshot pushed once per frame (`passId == 0x3e`).
/// Lights are deterministically ordered: ALL unshadowed `[0 .. unsh_light_count - 1]` first,
/// followed by ALL shadowed `[unsh_light_count .. lights.size() - 1]`.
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
    u32 unsh_light_count{0u};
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
    u32 spot_truncated{0u};
    bool cpu1_compacted{false};
    u32 cpu1_compacted_lights{0u};
    u32 rt_shadow_light_count{0u};
    u32 rt_cubemaps_bypassed{0u};

    std::vector<GpuClusteredLight> lights;
    std::vector<GpuClusteredSpotProj> spot_projs;
};

/// Fast atomic queries for CPU-1 guest hooks & God Menu UI (~1 ns).
[[nodiscard]] bool ClusteredLightsEnabledGlobal() noexcept;
[[nodiscard]] bool ClusteredLightsCpu1CompactAllowedGlobal() noexcept;
[[nodiscard]] u32 ClusteredLightsMaxLightsGlobal() noexcept;
[[nodiscard]] ClusteredLightsMode GetClusteredLightsMode() noexcept;

/// Thread-safe CPU-1 -> CPU-3 snapshot handoff (16-slot `seq`-indexed ring buffer).
/// Returns the assigned monotonic `snap_seq` (`>= 1`, or `0` when Clustered Lights is Off).
u64 PublishClusteredLightSnapshotGlobal(ClusteredLightCpuSnapshot&& snapshot);

/// Legacy `LightAcc` Vulkan draw categories observed on CPU 3 for audit & CPU-3 transition skipping.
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

/// G-Buffer + AO (`g_SSAOTexture`, slot=33) + Scene CB inputs captured for `ps_3fe9e964`
/// (GXLightDeferredAO) on the open 2-MRT HDR LightAcc RenderPass for single-pass clustered shading.
struct ClusteredLightShadeInputs {
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eDepthStencilReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView mat_view{};
    vk::ImageLayout mat_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView spec_view{};
    vk::ImageLayout spec_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView ao_view{};
    vk::ImageLayout ao_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView rt_local_diff_view{};
    vk::ImageView rt_local_spec_view{};
    bool use_rt_local_shadows{false};
    bool rt_local_split_right{false};
    u32 ao_img_index{0u};
    vk::Format ao_format{vk::Format::eUndefined};
    u32 ao_width{0u};
    u32 ao_height{0u};
    bool ao_from_slot33{false};
    vk::DescriptorBufferInfo ssbo1_info{};
    u32 d0_dword_offset{0u};
    vk::Format rt0_format{vk::Format::eB10G11R11UfloatPack32};
    vk::Format rt1_format{vk::Format::eR8G8B8A8Unorm};
    vk::Format depth_format{vk::Format::eUndefined};
    vk::Format stencil_format{vk::Format::eUndefined};
    vk::Viewport viewport{};
    vk::Rect2D scissor{};
    bool viewport_y_flip{true};
    u32 target_w{0u};
    u32 target_h{0u};
    float jitter_ndc_x{0.0f};
    float jitter_ndc_y{0.0f};
};

struct ClusteredLightPassStats {
    u64 frames_culled{0u};
    u64 frames_shaded{0u};
    u64 frames_shaded_empty{0u};
    u64 readbacks_completed{0u};
    u64 ring_waits{0u};
    u64 snap_misses{0u};
    u64 seq_sync_hits{0u};
    u64 seq_sync_misses{0u};
    u64 seq_fallback_latest{0u};
    u64 snap_overwrites{0u};
    u64 total_overflow_events{0u};
    u64 skipped_legacy_draws{0u};
    u64 cpu1_compacted_frames{0u};
    u64 cpu1_compacted_lights_sum{0u};
    u64 lights_total_sum{0u};
    u64 unsh_lights_sum{0u};
    u64 rb_non_empty_sum{0u};
    u64 rb_indices_sum{0u};
    u32 peak_lights_per_cluster{0u};
    u32 last_light_count{0u};
    u32 last_unsh_light_count{0u};
    u32 last_non_empty_clusters{0u};
    u32 last_indices_written{0u};
};

struct ClusteredLightsGlobalTelemetry {
    ClusteredLightsMode mode{ClusteredLightsMode::Off};
    bool gpu_ready{false};
    bool shade_ready{false};
    bool recent_overflow{false};
    ClusteredLightPassStats stats{};
};

class VkClusteredLightPass {
public:
    VkClusteredLightPass(const Instance& instance, Scheduler& scheduler,
                         PipelineCache* pipeline_cache = nullptr);
    ~VkClusteredLightPass();

    VkClusteredLightPass(const VkClusteredLightPass&) = delete;
    VkClusteredLightPass& operator=(const VkClusteredLightPass&) = delete;

    /// Startup PSO prewarm (invoked on `bb:PsoPrewarm` before gameplay; safe no-op when Off).
    void PrewarmPipelines();

    [[nodiscard]] bool IsEnabled() const noexcept {
        return mode_ != ClusteredLightsMode::Off;
    }

    [[nodiscard]] ClusteredLightsMode Mode() const noexcept {
        return mode_;
    }

    [[nodiscard]] bool DispatchedThisFrame() const noexcept {
        return dispatched_this_frame_;
    }

    [[nodiscard]] bool ShadedUnshadowedThisFrame() const noexcept {
        return shaded_unshadowed_this_frame_;
    }

    /// Resets per-frame latches and archives the previous frame's legacy `LightAcc` draw counters.
    void OnFrameStart() noexcept;

    /// Binds the exact CPU-1 `snap_seq` delivered in stream order by `DirectVk::Op::ClusteredLightBind`
    /// right before the frame's 2-MRT HDR `LightAcc` pass (`subPass=0x0e, phase=0x01`).
    void BindPendingSnapSeq(u64 snap_seq) noexcept {
        if (snap_seq != 0u) {
            pending_snap_seq_ = snap_seq;
        }
    }

    /// Records a legacy 2-MRT HDR `LightAcc` Vulkan draw for audit correlation (no-op when Off).
    void NoteLegacyLightAccDraw(u64 ps_hash) noexcept;

    /// Records a legacy unshadowed `LightAcc` draw skipped on CPU 3 (warm-up / transition frame).
    void NoteSkippedLegacyLightAccDraw(u64 ps_hash) noexcept;

    /// One-shot verification that a legacy local-light draw binds the exact same `g_SSAOTexture`
    /// (`slot=33`) `VkImage` & `VkImageView` that `ClusteredLights:Shade` sampled.
    void NoteLegacyLocalLightAoViewForAudit(vk::ImageView ao_view, u32 img_index,
                                            vk::Format img_format, u32 img_w, u32 img_h,
                                            u64 ps_hash, u32 shader_img_idx) noexcept;

    /// Runs `cluster_light_cull.comp` once per main-scene frame before the first 2-MRT HDR
    /// `LightAcc` draw. Returns `true` iff compute commands were recorded (which ends any active
    /// render pass via `scheduler.EndRendering()`).
    [[nodiscard]] bool ExecuteCull(u32 target_w, u32 target_h);

    /// Runs single-pass clustered unshadowed deferred lighting (`clustered_lights_shade.{vert,frag}`)
    /// INSIDE `ps_3fe9e964`'s already-open 2-MRT HDR RenderPass (additive `ONE + ONE`).
    /// Returns `true` iff Vulkan draw commands were recorded (caller must invalidate bound graphics
    /// pipeline/descriptor/dynamic state). Always updates `shaded_unshadowed_this_frame_`.
    [[nodiscard]] bool ExecuteShade(const ClusteredLightShadeInputs& in);

    /// Read-only GPU buffer accessors for clustered shading & v1.3.9 Froxel Fog / RT.
    [[nodiscard]] vk::Buffer ActiveLightsBuffer() const noexcept;
    [[nodiscard]] vk::Buffer ActiveSpotProjBuffer() const noexcept;
    [[nodiscard]] vk::Buffer ActiveGridBuffer() const noexcept;
    [[nodiscard]] vk::Buffer ActiveIndicesBuffer() const noexcept;
    [[nodiscard]] u32 ActiveLightCount() const noexcept {
        return active_light_count_;
    }
    [[nodiscard]] u32 ActiveUnshLightCount() const noexcept {
        return active_unsh_light_count_;
    }
    [[nodiscard]] u32 ActiveSpotProjCount() const noexcept {
        return active_spot_proj_count_;
    }
    [[nodiscard]] u32 ActiveRtShadowLightCount() const noexcept {
        return active_rt_shadow_light_count_;
    }
    [[nodiscard]] u32 ActiveRtCubemapsBypassed() const noexcept {
        return active_rt_cubemaps_bypassed_;
    }
    [[nodiscard]] bool ActiveZNegForward() const noexcept {
        return active_z_neg_forward_;
    }
    [[nodiscard]] bool ActiveDataValidForVolFog() const noexcept {
        return gpu_ready_ && dispatched_this_frame_ && active_snap_valid_ &&
               ActiveLightsBuffer() && ActiveGridBuffer() && ActiveIndicesBuffer();
    }
    [[nodiscard]] ClusterDepthParams ActiveDepthParams() const noexcept {
        return active_depth_params_;
    }
    [[nodiscard]] ClusteredLightPassStats Stats() const noexcept {
        return stats_;
    }

    /// Thread-safe snapshot of global telemetry for God Menu `[AB-SNAPSHOT]`.
    [[nodiscard]] static ClusteredLightsGlobalTelemetry SnapshotTelemetryGlobal() noexcept;

private:
    struct RingSlot {
        std::unique_ptr<VideoCore::Buffer> lights_buf;    ///< MemoryType::Stream (ReBAR VRAM)
        std::unique_ptr<VideoCore::Buffer> spot_proj_buf; ///< MemoryType::Stream (128 x 64 B)
        std::unique_ptr<VideoCore::Buffer> grid_buf;      ///< MemoryType::DeviceLocal
        std::unique_ptr<VideoCore::Buffer> indices_buf;   ///< MemoryType::DeviceLocal
        std::unique_ptr<VideoCore::Buffer> stats_dev_buf; ///< MemoryType::DeviceLocal (atomics target)
        std::unique_ptr<VideoCore::Buffer> stats_rb_buf;  ///< MemoryType::HostCached (throttled copy)
        u64 last_used_tick{0u};
        bool pending_readback{false};
        u32 uploaded_light_count{0u};
        u32 uploaded_spot_count{0u};
        u32 target_w{0u};
        u32 target_h{0u};
    };

    struct ShadePipelineKey {
        vk::Format rt0{vk::Format::eUndefined};
        vk::Format rt1{vk::Format::eUndefined};
        vk::Format depth{vk::Format::eUndefined};
        vk::Format stencil{vk::Format::eUndefined};
        bool operator==(const ShadePipelineKey&) const noexcept = default;
    };

    struct CachedShadePipeline {
        ShadePipelineKey key{};
        vk::UniquePipeline pipeline;
    };

    struct LegacyDrawCounters {
        u32 dir_ibl{0u};
        u32 unsh_pt{0u};
        u32 sh_pt{0u};
        u32 unsh_spot{0u};
        u32 sh_spot{0u};
        u32 line{0u};
        u32 other{0u};
        u32 skipped_unsh{0u};
    };

    struct PeriodicAccum {
        u64 frames{0u};
        u64 shaded_frames{0u};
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
        u64 spot_truncated{0u};
        u64 cpu1_compacted_frames{0u};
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
        u64 legacy_skipped{0u};
        u64 legacy_frames{0u};
    };

    bool EnsureGpuResources();
    bool EnsureShadeResources();
    vk::Pipeline GetOrCreateShadePipeline(const ShadePipelineKey& key);
    void UpdateCpu1CompactGate() noexcept;
    void PublishTelemetrySnapshot() noexcept;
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
    PipelineCache* pipeline_cache_{nullptr};
    bool gpu_ready_{false};
    bool gpu_init_failed_{false};
    bool shade_res_ready_{false};
    bool shade_init_failed_{false};
    bool dispatched_this_frame_{false};
    bool shaded_unshadowed_this_frame_{false};
    bool one_shot_audit_logged_{false};
    bool one_shot_sp_audit_logged_{false};
    bool one_shot_shade_audit_logged_{false};
    bool one_shot_ao_match_logged_{false};
    bool one_shot_rb_audit_pending_{false};
    vk::ImageView last_shade_ao_view_{};
    u32 last_shade_ao_img_index_{0u};
    vk::Format last_shade_ao_fmt_{vk::Format::eUndefined};
    u32 last_shade_ao_w_{0u};
    u32 last_shade_ao_h_{0u};
    bool last_shade_ao_from_slot33_{false};
    u64 pending_snap_seq_{0u};

    // Overflow auto-fallback health latch.
    bool recent_overflow_{false};
    u32 overflow_clean_readbacks_{0u};

    vk::UniqueDescriptorSetLayout cull_dsl_;
    vk::UniquePipelineLayout cull_pipe_layout_;
    vk::UniquePipeline cull_pipeline_;

    vk::UniqueDescriptorSetLayout shade_dsl_;
    vk::UniquePipelineLayout shade_pipe_layout_;
    vk::UniqueShaderModule shade_vs_mod_;
    vk::UniqueShaderModule shade_fs_mod_;
    vk::UniqueSampler point_sampler_;
    vk::UniqueSampler linear_sampler_;
    VideoCore::HostImage white_1x1_img_;
    vk::UniqueImageView white_1x1_view_;
    bool white_1x1_cleared_{false};
    std::vector<CachedShadePipeline> shade_pipelines_;

    std::array<RingSlot, kClusteredLightFramesInFlight> ring_{};
    u32 ring_cursor_{0u};
    u32 active_ring_slot_{0u};
    u32 active_light_count_{0u};
    u32 active_unsh_light_count_{0u};
    u32 active_spot_proj_count_{0u};
    u32 active_rt_shadow_light_count_{0u};
    u32 active_rt_cubemaps_bypassed_{0u};
    bool active_snap_valid_{false};
    bool active_truncated_{false};
    bool active_cpu1_compacted_{false};
    bool active_z_neg_forward_{false};
    ClusterDepthParams active_depth_params_{};

    ClusteredLightCpuSnapshot last_snapshot_{};
    bool has_last_snapshot_{false};

    LegacyDrawCounters cur_frame_legacy_{};
    bool cur_frame_saw_legacy_{false};

    ClusteredLightPassStats stats_{};
    PeriodicAccum periodic_{};
    u64 last_periodic_log_ns_{0u};
    u64 last_rb_copy_ns_{0u};
};

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 3): Static G-Buffer Compute Culler & Multi-Draw Indirect Executor.
//
// Descriptor Set Contract (strictly preserved across Tier 2 and Stage 2 RT):
//   - Set 0: VkGbufMdiPass push descriptors (MeshesHot, MeshesCold, Instances, VisibleInstIds,
//            EntityGbufCold, GbufMdiFrameUbo).
//   - Set 1: Empty layout reserved for Character Motion Vectors 16 B UBO (never repurposed).
//   - Set 2: BindlessRegistry (`texture2D[]`, `sampler[]`, `GpuMaterialEntry[]`).
//
// Wave 1 Step 3.3b (Phase B — Active 1L + 2LAlb + 2LFull + Cutout1L + Near Early-Z < 16 m):
//   - Runs `gbuf_cull.comp` into the 8-slot ring + zero-stall readback of all 17 buckets
//     (skipped cleanly with 0 idle GPU work in Active mode when ForceLegacy blocks rendering).
//   - Supports Native 6-MRT (`0x3F`), 7-MRT RG32UI Object Motion Vectors (`0xBF`, slot 6 unused,
//     slot 7 `colorWriteMask = {}` preserving `{0, -1.0f}` camera motion), and reduced-resolution
//     `SceneTargets` proxies (with sub-pixel viewport jitter + `SceneMipBias` gradient scaling).
//   - Default `Active (1)` on `beta`; explicit `BB_GPU_GBUF_MDI=0` uses `0 B` VRAM / `0.000 ms` CPU.
#pragma once

#include <array>

#include "common/types.h"
#include "render/scheduler.h"
#include "render/static_mesh_registry_types.h"
#include "render/vk_static_mesh_registry.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class BindlessRegistry;
struct BindlessMaterialCbAuditSample;
class Instance;
class PipelineCache;
class Runtime;
class Scheduler;

struct GbufMdiTargetAudit {
    bool valid{false};
    u32 color_count{0};
    bool has_depth{false};
    bool has_stencil{false};
    bool proxy_active{false};
    bool motion_mrt_active{false};
    u32 mrt_mask{0};
    u32 target_width{0};
    u32 target_height{0};
    u32 base_width{0};
    u32 base_height{0};
    std::array<vk::Format, 6> color_formats{};
    vk::Format depth_format{vk::Format::eUndefined};
    u32 live_stencil_op_val{0};
    u32 live_stencil_mask{0xFFu};
    u32 live_stencil_write_mask{0xFFu};
    bool live_stencil_enable{false};
    u32 live_depth_func{0};
    bool live_depth_enable{false};
    u32 trig_ps_hash{0};
    bool trig_stencil_bad{false};
};

struct GbufMdiRenderTargets {
    bool ready{false};
    RenderState render_state{};
    u32 width{0};
    u32 height{0};
    u32 stencil_ref{0x09u};
    u32 stencil_compare_mask{0xFFu};
    u32 stencil_write_mask{0xFFu};
    bool motion_mrt{false};
    std::array<float, 2> jitter{};
    float mip_lod_bias{0.0f};
    std::array<vk::Format, 6> color_formats{};
    vk::Format depth_format{vk::Format::eUndefined};
    vk::Image depth_image{};
    vk::ImageView depth_sampled_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eUndefined};
    vk::ImageAspectFlags depth_aspect_mask{vk::ImageAspectFlagBits::eDepth};
    u32 depth_base_layer{0};
};

struct GbufMdiPassStats {
    u64 frames_culled{0};
    u64 frames_rendered{0};
    u64 target_ok{0};
    u64 target_misses{0};
    u64 frame_fetch_misses{0};
    u32 last_mrt_mask{0};
    u32 last_width{0};
    u32 last_height{0};
    bool last_proxy_active{false};
    bool last_motion_mrt{false};
    bool last_rendered_active{false};
    bool last_hiz_active{false};
    bool last_gpu_lod_active{false};
    bool last_depth_prepass_active{false};
    u32 last_hiz_mip0_w{0};
    u32 last_hiz_mip0_h{0};
    u64 trig_st_bad{0};
    u32 last_trig_st_bad_ps_hash{0};
};

struct GbufMdiGlobalTelemetry {
    bool available{false};
    GbufMdiMode mode{GbufMdiMode::Off};
    GbufMdiPassStats pass{};
    GbufMdiCullReadbackStats rb{};
    StaticMeshRegistry::GbufLegacySkipStats skip{};
    GbufLiveMatIdAudit lset{};
    u64 dup_entities_evicted{0};
};

/// Zero-allocation callback allowing `VkGpuSkinningPass` to record Skinned G-Buffer MDI draws
/// inline inside `VkGbufMdiPass`'s already-open Dynamic Rendering pass (B6-3).
struct GbufMdiInlineOverlay {
    void* ctx{nullptr};
    void (*record_fn)(void* ctx){nullptr};
    bool executed{false};
};

class VkGbufMdiPass {
public:
    VkGbufMdiPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                  StaticMeshRegistry& registry, BindlessRegistry& bindless,
                  PipelineCache* pipeline_cache = nullptr,
                  VideoCore::TextureCache* texture_cache = nullptr);
    ~VkGbufMdiPass();

    VkGbufMdiPass(const VkGbufMdiPass&) = delete;
    VkGbufMdiPass& operator=(const VkGbufMdiPass&) = delete;

    /// Startup PSO prewarm (invoked on `bb:PsoPrewarm` before gameplay; safe no-op when Off).
    void PrewarmPipelines(bool motion_mrt);

    /// Executes main-scene `gbuf_cull.comp` outside RenderPass + zero-stall readback; when
    /// `BB_GPU_GBUF_MDI == 1`, `frame.flags` enables ActiveRender, and `render_targets` is ready,
    /// executes Phase B 6-MRT G-Buffer MDI (`1L` + `2LAlb` + Near Early-Z `< 16 m`).
    [[nodiscard]] bool ExecuteFrame(u32 frame_id, const GbufMdiTargetAudit& target_audit,
                                    const GbufMdiRenderTargets* render_targets = nullptr,
                                    GbufMdiInlineOverlay* inline_overlay = nullptr);

    [[nodiscard]] bool IsEnabled() const noexcept {
        return mode_ != GbufMdiMode::Off && registry.IsGbufAvailable();
    }

    [[nodiscard]] GbufMdiMode Mode() const noexcept {
        return mode_;
    }

    [[nodiscard]] GbufMdiPassStats Stats() const noexcept {
        return stats_;
    }

    [[nodiscard]] static GbufMdiGlobalTelemetry SnapshotTelemetryGlobal() noexcept;

private:
    bool EnsurePipelines();
    bool EnsureHiZPyramid(u32 src_w, u32 src_h);
    void DestroyHiZResourcesImmediate();
    bool EnsurePointLightHiZResources();
    void DestroyPointLightHiZResourcesImmediate();
    void PollPointLightHiZReadbacks();
    void RecordPointLightHiZCull(const GbufMdiFrameSubmit& frame,
                                 const std::array<float, 3>& cur_eye,
                                 bool hiz_rebuilt_this_frame);
    void RecordHiZBuild(vk::Image depth_image, vk::ImageView depth_sampled_view,
                        vk::ImageLayout depth_layout, vk::ImageAspectFlags depth_aspect_mask,
                        u32 depth_base_layer, u32 src_w, u32 src_h, u64 prof_key,
                        const char* prof_label);
    bool EnsureGraphicsPipelines(const std::array<vk::Format, 6>& color_formats,
                                 vk::Format depth_format, bool motion_mrt, bool use_depth_prepass);
    void MaybeLogCbAuditOnce(const GbufMdiFrameSubmit& frame,
                             const GbufMdiTargetAudit& target_audit);
    void LogCbAuditLine(const char* tag, const GbufMdiFrameSubmit& frame,
                        const GbufMdiTargetAudit& target_audit,
                        const EntityGbufColdAuditSample* pre_ec = nullptr,
                        const BindlessMaterialCbAuditSample* pre_mc = nullptr);
    void MaybeLogLegacyTexProbeOnce();
    void MaybeLogPeriodicStats();
    void LogSummary(const char* reason);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    StaticMeshRegistry& registry;
    BindlessRegistry& bindless;
    PipelineCache* pipeline_cache_{nullptr};
    VideoCore::TextureCache* texture_cache_{nullptr};

    GbufMdiMode mode_{GbufMdiMode::Off};
    bool depth_prepass_env_enabled_{false};
    bool depth_prepass_locked_off_{false};
    bool pipelines_ready_{false};
    bool cb_audit_logged_{false};
    bool cb_audit_post_resync_logged_{false};
    bool tex_probe_logged_{false};
    bool bindless_warned_{false};
    u64 first_resync_seen_frame_{0};
    std::unique_ptr<u8[]> scratch_live_mat_ids_;  // Lazy 16 KiB scratch (0 B when GbufMdi Off)
    std::unique_ptr<u8[]> scratch_live_mat_srcs_; // Lazy 16 KiB scratch (0 B when GbufMdi Off)
    std::unique_ptr<u32[]> scratch_entity_states_; // Lazy 64 KiB scratch (0 B when GbufMdi Off)
    GbufLiveMatIdAudit last_lset_audit_{};

    // Compute culling pipeline (Set 0 push descriptors: 11 SSBOs + 1 sampled Hi-Z image + 28 B PC).
    vk::UniqueDescriptorSetLayout cull_dsl_;
    vk::UniquePipelineLayout cull_pipe_layout_;
    vk::UniquePipeline cull_pipeline_;

    // Wave 5: Single-wave per-bucket LDS Front-to-Back bitonic sort + MDI emit (`gbuf_sort.comp`).
    vk::UniqueDescriptorSetLayout sort_dsl_;
    vk::UniquePipelineLayout sort_pipe_layout_;
    vk::UniquePipeline sort_pipeline_;

    // Wave 2 Step 4.1 / 4.1c: Autonomous Forward-Z Max-Z Hi-Z pyramid builder (`gbuf_hiz_build.comp`).
    vk::UniqueSampler hiz_nearest_sampler_;
    vk::UniqueDescriptorSetLayout hiz_build_dsl_;
    vk::UniquePipelineLayout hiz_build_pipe_layout_;
    vk::UniquePipeline hiz_build_pipeline_;
    VideoCore::HostImage hiz_dummy_image_;
    vk::UniqueImageView hiz_dummy_view_;
    bool hiz_dummy_initialized_{false};
    bool hiz_r32f_storage_supported_{false};
    VideoCore::HostImage hiz_pyramid_;
    vk::ImageView hiz_full_view_{};
    std::array<vk::ImageView, 12> hiz_mip_views_{};
    HiZPyramidDims hiz_dims_{};
    bool hiz_pyramid_in_read_layout_{false};
    bool prev_hiz_valid_{false};
    std::array<float, 4> prev_vp_row0_{};
    std::array<float, 4> prev_vp_row1_{};
    std::array<float, 4> prev_vp_row2_{};
    std::array<float, 4> prev_vp_row3_{};
    std::array<float, 3> prev_eye_xyz_{};
    u32 prev_hiz_src_w_{0};
    u32 prev_hiz_src_h_{0};
    bool prev_hiz_proxy_active_{false};
    u32 prev_hiz_inst_count_{0};
    u64 prev_hiz_state_hash_{0};
    u64 prev_hiz_flip_{0};
    u32 prev_hiz_stationary_streak_{0};
    u64 hiz_build_gen_{0};
    u64 hiz_skip_hits_{0};
    u64 hiz_skip_fail_vp_{0};
    u64 hiz_skip_fail_eye_{0};
    u64 hiz_skip_fail_inst_{0};
    u64 hiz_skip_fail_state_{0};
    u64 hiz_skip_fail_streak_{0};

    // Enhanced Dynamic Shadows Phase 2: GPU Hi-Z Point-Light Sphere Occlusion Culling
    // (lazy 16 KiB 8-slot host-visible coherent ring; 0 B VRAM / 0 GPU work when unused).
    static constexpr u32 kPointLightHiZRingSlots = 8u;
    struct PointLightHiZRingSlot {
        bool in_flight{false};
        u64 submit_tick{0};
        u64 query_gen{0};
        u64 hiz_build_gen{0};
        u32 count{0};
        std::array<u16, 64> slot_ids{};
        std::array<std::array<float, 4>, 64> spheres{};
    };
    struct PointLightHiZCache {
        bool valid{false};
        u64 hiz_build_gen{0};
        u32 count{0};
        u64 vis_mask{~0ull};
        std::array<u16, 64> slot_ids{};
        std::array<std::array<float, 4>, 64> spheres{};
    };
    vk::UniqueDescriptorSetLayout pl_hiz_dsl_;
    vk::UniquePipelineLayout pl_hiz_pipe_layout_;
    vk::UniquePipeline pl_hiz_pipeline_;
    vk::Buffer pl_hiz_ring_buf_{};
    VmaAllocation pl_hiz_ring_alloc_{nullptr};
    u8* pl_hiz_ring_mapped_{nullptr};
    std::array<PointLightHiZRingSlot, kPointLightHiZRingSlots> pl_hiz_slots_{};
    PointLightHiZCache pl_hiz_cache_{};
    u64 pl_hiz_cache_hits_{0};
    u32 pl_hiz_next_slot_{0};
    u64 pl_hiz_last_published_gen_{0};
    bool pl_hiz_ready_{false};
    bool pl_hiz_failed_{false};

    // Graphics Pipeline Layout Contract (strictly preserved across Tier 2 and Stage 2 RT):
    //   Set 0 = GbufMdi push descriptors, Set 1 = Empty (Character Motion Vectors), Set 2 = Bindless.
    // Declaration order guarantees pipelines -> layout -> empty pool -> DSLs destruction sequence.
    vk::UniqueDescriptorSetLayout gfx_set0_dsl_;
    vk::UniqueDescriptorSetLayout gfx_set1_empty_dsl_;
    vk::UniqueDescriptorPool gfx_set1_empty_pool_;
    vk::DescriptorSet gfx_set1_empty_set_{};
    vk::UniquePipelineLayout gfx_pipe_layout_;

    // Lazy Phase B Graphics PSOs (allocated ONLY when BB_GPU_GBUF_MDI == 1; 0 B in Off / Audit).
    // Two independent slots allow instant zero-stall live A/B switching of DepthPrePass ON/OFF:
    //   [0] = DepthPrePass OFF (`eLessOrEqual` + `depthWrite = VK_TRUE`)
    //   [1] = DepthPrePass ON  (`eEqual` + `depthWrite = VK_FALSE` + 2 depth-only pre-pass PSOs)
    struct GfxPipeSet {
        bool ready{false};
        std::array<vk::Format, 6> color_formats{};
        vk::Format depth_format{vk::Format::eUndefined};
        bool motion_mrt{false};
        vk::UniquePipeline depth_back;
        vk::UniquePipeline depth_none;
        vk::UniquePipeline p1l_back;
        vk::UniquePipeline p1l_none;
        vk::UniquePipeline p2l_alb_back;
        vk::UniquePipeline p2l_alb_none;
        vk::UniquePipeline p2l_full_back;
        vk::UniquePipeline p2l_full_none;
        vk::UniquePipeline cutout_1l_back;
        vk::UniquePipeline cutout_1l_none;
    };
    std::array<GfxPipeSet, 2> gfx_pipe_sets_{};

    GbufMdiPassStats stats_{};
    u64 last_log_ns_{0};
    u64 last_rb_copy_ns_{0};

    // Live God Menu MDI Draw Bisector state (0.000 ms when OFF).
    vk::Buffer bisect_pins_buf_{};
    VmaAllocation bisect_pins_alloc_{nullptr};
    u8* bisect_pins_mapped_{nullptr};
    bool bisect_was_enabled_{false};
    std::vector<u32> bisect_snapshot_insts_;
    u32 bisect_published_total_{0};
    u32 bisect_published_lo_{0};
    u32 bisect_published_hi_{0};
    u32 bisect_range_refresh_ticks_{0};
    bool bisect_published_valid_{false};
};

} // namespace Vulkan

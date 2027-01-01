// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3B (v1.3.9-beta): Unified Multi-Bounce Path Tracer + ReSTIR GI (`VkPathTracerPass`).
//
// Collapses separate `RTAO` + `RT-GI` + `RT Reflections` into one coherent multi-bounce integrator:
//   1. `rt_pt_trace.comp`: Half-res 1st-bounce Diffuse (cosine hemisphere / 2-cand RIS on High) +
//      Glossy Specular (`Heitz 2018 GGX VNDF`) + 2nd-bounce Moon shadow + 64 LDS Clustered lights +
//      Emissive hits + live `VkRtRadianceHashGrid` (`PT-3A`) 2nd/3rd/infinite-bounce lookup AND
//      360-deg off-screen 1st-bounce injection back into `VkRtRadianceHashGrid`!
//   2. `rt_pt_restir_gi_temporal.comp`: Motion-reprojected Temporal ReSTIR GI reuse (in-place!).
//   3. `rt_pt_restir_gi_spatial.comp`: Unbiased Bitterli (2022) Pairwise-MIS Spatial ReSTIR GI +
//      opaque confirmation visibility ray -> demodulated diffuse irradiance + next-frame history.
//   4. `rt_pt_denoise_temporal.comp`: Dual-channel Temporal accumulation (Diffuse surface motion +
//      Parallax Virtual-Hit Specular reprojection + 3x3 variance color-box clamping).
//   5. `rt_pt_denoise_atrous.comp`: Joint-bilateral Dual-Channel A-Trous (`step=1` Low, `1,2,4` M/H).
//   6. `rt_pt_composite.frag`: Full-res 1440p depth+normal bilateral upsample & exact Bloodborne
//      PBR Albedo + Schlick Fresnel additive composite (+ 5 standalone X-Ray / Split debug modes).
//
// Invariants:
//   - Strictly `0.00 ms` GPU and `0 B` VRAM when `Off` (`lazy` init + `gpu_timeline` reclaim).
//   - Strictly `126.56 MiB <= 140 MiB` VRAM @ 2560x1440.
//   - Strictly `0 OpImageFetch` across all 6 shaders; specialized on `constant_id = 7` (OMM).
//   - Strictly preserves Descriptor Set Contract `0 -> 1 [empty] -> 2 [Bindless]`.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>

#include "common/types.h"
#include "render/rt_path_tracer_types.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class BindlessRegistry;
class Instance;
class PipelineCache;
class Runtime;
class Scheduler;
class VkClusteredLightPass;
class VkRtAccelManager;
class VkRtRadianceHashGrid;

struct RtPathTracerFrameInputs {
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView mat_view{};
    vk::ImageLayout mat_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView g0_view{};
    vk::ImageLayout g0_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView g2_view{};
    vk::ImageLayout g2_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    vk::DescriptorBufferInfo dir_ssbo_info{};
    u32 dir_d0_dword_offset{0u};
    bool dir_valid{false};
    vk::DescriptorBufferInfo fog_ssbo_info{};
    u32 fog_d0_dword_offset{0u};
    bool fog_valid{false};
    const VkClusteredLightPass* clustered_lights{nullptr};
    CameraMotion::SsrCameraSnapshot cam{};
    float bounce_intensity{1.0f};
    int debug_mode{0}; // 0..5 (RtPathTracerDebugMode)
};

class VkPathTracerPass {
public:
    VkPathTracerPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                     VkRtAccelManager& rt_accel, VkRtRadianceHashGrid* rt_hash_grid = nullptr,
                     BindlessRegistry* bindless = nullptr,
                     PipelineCache* pipeline_cache = nullptr);
    ~VkPathTracerPass();

    VkPathTracerPass(const VkPathTracerPass&) = delete;
    VkPathTracerPass& operator=(const VkPathTracerPass&) = delete;

    [[nodiscard]] bool IsHardwareSupported() const noexcept;

    /// Resets per-frame execution latches.
    void OnFrameStart() noexcept;

    /// Polls completed GPU timings/counters, drains deferred deletions, and reclaims 100% VRAM
    /// when Path Tracing is disabled.
    void ProcessFrameMaintenance();

    /// Releases all half-res targets, reservoir buffers, UBOs, and pools cleanly via `gpu_timeline`.
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Executes the unified 6-pass Path Tracer and composites additively onto linear HDR
    /// (`hdr_image` / `proxy_img`) right after `VkRtRestirDiPass` & `VkRtRadianceHashGrid`.
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtPathTracerFrameInputs& in, int mode,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u);

    /// Renders standalone X-Ray debug views (`debug_mode = 2..5`) inside `NativePostFX`.
    [[nodiscard]] bool ExecuteDebugBlit(
        int debug_mode, float bounce_intensity, vk::Format hdr_format, vk::ImageView hdr_rt_view,
        vk::Image proxy_img, vk::ImageLayout proxy_restore_layout, u32 width, u32 height,
        vk::ImageView fallback_depth_view = VK_NULL_HANDLE,
        vk::ImageLayout fallback_depth_layout = vk::ImageLayout::eShaderReadOnlyOptimal);

    [[nodiscard]] bool ExecutedThisFrame() const noexcept { return ran_this_frame_; }
    /// Current frame's specular history view (`RGBA16F` in `eShaderReadOnlyOptimal`, `.a = world hit distance`).
    [[nodiscard]] vk::ImageView SpecularHitDistView() const noexcept {
        const u32 cur_h = hist_slot_ & 1u;
        return (ran_this_frame_ && spec_hist_[cur_h].view) ? *spec_hist_[cur_h].view
                                                           : vk::ImageView{};
    }
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
    [[nodiscard]] static RtPathTracerStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_path_tracer.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 diff_rays{0u};
        u32 spec_rays{0u};
        u32 hash_hits{0u};
        u32 hash_writes{0u};
        float diff_bounce_luma{0.0f};
        float spec_mirror_luma{0.0f};
        float frame2_diff_luma{0.0f};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    // Queries: 0..1 Trace, 2..3 RestirTemp, 4..5 RestirSpat, 6..7 DenoiseTemp,
    //          8..9 DenoiseAtrous, 10..11 Composite
    static constexpr u32 kQueriesPerFrame = 12u;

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
        vk::Format format{vk::Format::eUndefined};
        u32 width{0u};
        u32 height{0u};
        u64 size_bytes{0u};
    };

    struct DeferredItem {
        u64 retire_tick{0u};
        OwnedImage image{};
        OwnedBuffer buffer{};
        vk::UniqueQueryPool query_pool{};
    };

    struct FrameRingSlot {
        OwnedBuffer ubo{};
        OwnedBuffer stats_buf{}; // [0..31]=Diffuse+Spatial counters, [256..287]=Spec counters
        vk::DescriptorSet trace_set0{VK_NULL_HANDLE};
        vk::DescriptorSet spec_trace_set0{VK_NULL_HANDLE};
        vk::DescriptorSet restir_temp_set0{VK_NULL_HANDLE};
        vk::DescriptorSet restir_spat_set0{VK_NULL_HANDLE};
        vk::DescriptorSet denoise_temp_set0{VK_NULL_HANDLE};
        std::array<vk::DescriptorSet, 3> atrous_set0{};
        vk::DescriptorSet comp_set0{VK_NULL_HANDLE};
        vk::DescriptorSet debug_set0{VK_NULL_HANDLE};
        vk::UniqueQueryPool timing_pool{};
        u64 last_used_tick{0u};
        bool timing_pending{false};
    };

    struct CompPipeKey {
        vk::Format fmt{vk::Format::eUndefined};
        bool opaque_debug{false};
        bool operator==(const CompPipeKey& o) const noexcept {
            return fmt == o.fmt && opaque_debug == o.opaque_debug;
        }
    };
    struct CompPipeKeyHash {
        size_t operator()(const CompPipeKey& k) const noexcept {
            return (static_cast<size_t>(k.fmt) << 1u) ^ (k.opaque_debug ? 1u : 0u);
        }
    };

    bool EnsureInitialized();
    bool EnsurePipelines();
    bool EnsureTargets(u32 full_w, u32 full_h);
    bool EnsureFallbackResources();
    [[nodiscard]] vk::Pipeline GetOrCreateCompositePipeline(vk::Format color_format,
                                                            bool opaque_debug);

    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                const char* debug_name, bool host_visible = true,
                                                bool track_vram = true);
    [[nodiscard]] OwnedImage CreateOwnedImage(u32 width, u32 height, vk::Format fmt,
                                              const char* debug_name, bool track_vram = true);
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void DestroyOwnedImageNow(OwnedImage& im) noexcept;
    void RetireImageDeferred(u64 retire_tick, OwnedImage& im);
    void RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b);
    void RetireQueryPoolDeferred(u64 retire_tick, vk::UniqueQueryPool& qp);
    void DrainDeferredDeletions(bool force_all);
    void PollCompletedTimings();
    void PublishStats() const noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    VkRtAccelManager& rt_accel_;
    VkRtRadianceHashGrid* rt_hash_grid_{nullptr};
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};

    bool hw_supported_{false};
    bool initialized_{false};
    bool pipes_ready_{false};
    bool init_failed_{false};
    bool was_active_{false};
    bool ran_this_frame_{false};
    bool targets_primed_{false};
    double timestamp_period_ns_{1.0};

    vk::UniqueSampler samp_point_;
    vk::UniqueSampler samp_linear_;

    vk::UniqueDescriptorSetLayout trace_set0_dsl_;
    vk::UniqueDescriptorSetLayout spec_trace_set0_dsl_;
    vk::UniqueDescriptorSetLayout restir_temp_set0_dsl_;
    vk::UniqueDescriptorSetLayout restir_spat_set0_dsl_;
    vk::UniqueDescriptorSetLayout denoise_temp_set0_dsl_;
    vk::UniqueDescriptorSetLayout atrous_set0_dsl_;
    vk::UniqueDescriptorSetLayout comp_set0_dsl_;
    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorPool desc_pool_;
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};

    vk::UniquePipelineLayout trace_pipe_layout_;
    vk::UniquePipelineLayout spec_trace_pipe_layout_;
    vk::UniquePipelineLayout restir_temp_pipe_layout_;
    vk::UniquePipelineLayout restir_spat_pipe_layout_;
    vk::UniquePipelineLayout denoise_temp_pipe_layout_;
    vk::UniquePipelineLayout atrous_pipe_layout_;
    vk::UniquePipelineLayout comp_pipe_layout_;

    vk::UniquePipeline trace_pipe_;
    vk::UniquePipeline spec_trace_pipe_;
    vk::UniquePipeline restir_temp_pipe_;
    vk::UniquePipeline restir_spat_pipe_;
    vk::UniquePipeline denoise_temp_pipe_;
    vk::UniquePipeline atrous_pipe_;
    vk::UniqueShaderModule comp_vs_;
    vk::UniqueShaderModule comp_fs_;
    std::unordered_map<CompPipeKey, vk::UniquePipeline, CompPipeKeyHash> comp_pipes_;

    // Fallback dummy resources (for standalone GPU self-test or inactive optional inputs)
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_;
    vk::UniqueDescriptorPool fallback_set2_pool_;
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};
    OwnedBuffer fallback_mat_buf_{};
    OwnedBuffer dummy_ssbo_{};
    OwnedImage dummy_rgba_img_{};

    std::array<FrameRingSlot, kFramesInFlight> ring_{};
    u32 ring_cursor_{0u};
    u32 active_ring_slot_{0u};

    // Half-res Path Tracer targets (lazily allocated; strictly 0 B when Off)
    u32 full_w_{0u};
    u32 full_h_{0u};
    u32 half_w_{0u};
    u32 half_h_{0u};
    OwnedBuffer gi_res_work_{};
    OwnedBuffer gi_res_hist_{};
    OwnedImage raw_diff_{};
    OwnedImage raw_spec_{};
    std::array<OwnedImage, 2> diff_hist_{};
    std::array<OwnedImage, 2> spec_hist_{};
    OwnedImage diff_ping_{};
    OwnedImage spec_ping_{};
    std::array<OwnedImage, 2> gbuf_hist_{};

    CameraMotion::SsrCameraSnapshot prev_cam_{};
    CameraMotion::SsrCameraSnapshot last_cam_{};
    bool has_prev_cam_{false};
    u32 hist_slot_{0u};
    u32 last_atrous_passes_{3u};
    u32 frame_idx_{0u};
    u64 last_submit_tick_{0u};
    u64 total_vram_bytes_{0u};

    std::deque<DeferredItem> deferred_;
    RtPathTracerStatsSnapshot stats_{};
};

} // namespace Vulkan

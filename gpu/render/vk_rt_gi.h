// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Standalone & Fused Hardware RTAO (`ps_c45c51cb` -> native
// `R8Unorm [r13+0xc0]`) + Pure Additive Hardware RT-GI (`ps_32e47788`, `VK_KHR_ray_query`).
//
// Owns:
//   - Stage 3C (Full-Res Checkerboard Hardware RTAO, at `ps_c45c51cb` BEFORE `ps_3fe9e964` IBL):
//       * `rt_rtao_trace.comp`: compact half-width `(w/2) x h` dispatch (100% RT Core warp
//         occupancy, zero 720p upsampling!): packs full-res `rtao_gbuf` (`z16|ox8|oy8`) and traces
//         1 cosine-hemisphere ray per checkerboard pixel with alpha-cutout + `8 mm` `N_geo` bias;
//         when fused with RT-GI, extends even-row rays to `18-22 m` and populates `gi_hit_cache_`!
//       * `rt_rtao_temporal.comp`: native full-res checkerboard accumulation (`R16Uint`: 12-bit AO + 4-bit len)
//       * `rt_rtao_atrous.comp`: 2-pass full-res edge-stopping A-Trous (`step = 1, 2`), writing
//         linear AO to `rtao_raw_` AND `pow(ao, ao_power)` directly into native `R8Unorm [r13+0xc0]`!
//   - Stage 3D (Hardware RT-GI, at `ps_32e47788` `GXLightComposite`, superseding `SSGI`):
//       * `rt_gi_rad_spd.comp`: 4-mip firefly-clamped `B10G11R11F` HDR radiance pyramid
//       * `rt_gi_trace.comp`: consumes fused `RG32Uint` hit cache (0 primary rays!) or traces
//         1 standalone GI ray -> Screen HDR Reuse + 360-deg 96-light LDS analytical shading +
//         36 m Moon shadow ray + `R8Uint` Hit Source Mask
//       * `rt_gi_temporal.comp`: 100% 16-bit FP16 (`RGBA16F`) temporal accumulation + `RG16F` moments
//       * `rt_gi_atrous.comp`: 3-pass variance-guided A-Trous (`step = 1, 2, 4`)
//       * `rt_gi_composite.frag`: pure additive (`ONE + ONE`, ZERO post-lighting AO -> 0 double AO!)
//   - Standardized X-Ray Debug Blits (`rt_gi_debug_blit.frag`: GI Irradiance / GI Hit Source Mask /
//     Hardware RTAO Only), strictly `0 OpImageFetch`, `<= 64 MiB` VRAM combined @ 1440p
//     (`~21.1 MiB` RTAO-only, `~44.3 MiB` GI-only, `~61.8 MiB` combined, `0 B` when Off).
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>

#include "common/types.h"
#include "render/rt_gi_types.h"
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

struct RtRtaoFrameInputs {
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView dst_ao_view{}; ///< Full-res `R8Unorm [r13+0xc0]` storage view (`eGeneral`)
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    u32 width{0u};
    u32 height{0u};
    CameraMotion::SsrCameraSnapshot cam{};
    int also_rt_gi_mode{0}; ///< 0=standalone RTAO, 1=fused w/ RT-GI Med, 2=fused w/ RT-GI High
    int rtao_debug_mode{0}; ///< 2=Split (Left Off | Right RTAO)
};

struct RtGiFrameInputs {
    vk::ImageView g0_view{};
    vk::ImageLayout g0_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView g2_view{};
    vk::ImageLayout g2_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    vk::DescriptorBufferInfo dir_ssbo_info{}; ///< Live `ps_d92266b9` Moon/fill LightSet table
    u32 dir_d0_dword_offset{0u};
    bool dir_valid{false};
    vk::DescriptorBufferInfo fog_ssbo_info{}; ///< Live `ps_32e47788` GPARAM fog/sky LightSet table
    u32 fog_d0_dword_offset{0u};
    bool fog_valid{false};
    const VkClusteredLightPass* clustered_lights{nullptr};
    CameraMotion::SsrCameraSnapshot cam{};
    float intensity{1.0f};
};

class VkRtGiPass {
public:
    VkRtGiPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
               VkRtAccelManager& rt_accel, BindlessRegistry* bindless = nullptr,
               PipelineCache* pipeline_cache = nullptr);
    ~VkRtGiPass();

    VkRtGiPass(const VkRtGiPass&) = delete;
    VkRtGiPass& operator=(const VkRtGiPass&) = delete;

    /// Commits previous frame camera and resets per-frame execution latches.
    void OnFrameStart() noexcept;

    /// Drains deferred deletions, polls completed GPU timings, and lazily releases unused
    /// sub-pools (`RTAO` / `RT-GI` / `gi_hit_cache_`) or 100% of VRAM (`0 B`) when both are Off.
    void ProcessFrameMaintenance();

    /// Releases all target images, UBOs, descriptor pools, and query pools cleanly via
    /// `gpu_timeline`. Pass `wait_idle = true` strictly on shutdown or unit tests.
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Stage 3C: Executes Hardware RTAO at `ps_c45c51cb`, writing full-res denoised AO directly
    /// into Bloodborne's native `R8Unorm [r13+0xc0]` target BEFORE `ps_3fe9e964` IBL/Specular AO.
    /// When `in.also_rt_gi_mode > 0`, fuses Ray 1 to populate `gi_hit_cache_` (`RG32Uint`).
    [[nodiscard]] bool ExecuteRtaoStage(const RtRtaoFrameInputs& in);

    /// Stage 3D: Executes Pure Additive Hardware RT-GI onto `hdr_image` (or reduced `proxy_img`)
    /// right after `ps_32e47788` (`GXLightComposite`), superseding screen-space `SSGI`.
    /// Automatically consumes `gi_hit_cache_` with 0 primary rays if `ExecuteRtaoStage` fused it!
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtGiFrameInputs& in, int mode,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u);

    /// Renders `RT-GI Debug View` (`3` = GI Irradiance Only, `4` = GI Hit Source Mask)
    /// onto `hdr_rt_view` inside `NativePostFx` (proxy-res & HDR10 safe).
    [[nodiscard]] bool ExecuteDebugBlit(u32 debug_mode, float intensity, vk::Format hdr_format,
                                        vk::ImageView hdr_rt_view, vk::Image proxy_img,
                                        vk::ImageLayout proxy_restore_layout, u32 width,
                                        u32 height,
                                        vk::ImageView fallback_depth_view = VK_NULL_HANDLE,
                                        vk::ImageLayout fallback_depth_layout =
                                            vk::ImageLayout::eShaderReadOnlyOptimal);

    /// Renders `RTAO Debug View` (`3` = Hardware RTAO Only) onto `hdr_rt_view` inside `NativePostFx`.
    [[nodiscard]] bool ExecuteRtaoDebugBlit(vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                            vk::Image proxy_img,
                                            vk::ImageLayout proxy_restore_layout, u32 width,
                                            u32 height,
                                            vk::ImageView fallback_depth_view = VK_NULL_HANDLE,
                                            vk::ImageLayout fallback_depth_layout =
                                                vk::ImageLayout::eShaderReadOnlyOptimal);

    [[nodiscard]] bool ExecutedThisFrame() const noexcept { return ran_this_frame_; }
    [[nodiscard]] bool RtaoExecutedThisFrame() const noexcept { return rtao_ran_this_frame_; }
    [[nodiscard]] bool RtaoFusedThisFrame() const noexcept { return rtao_fused_this_frame_; }
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, God Menu & `[AB-SNAPSHOT]`.
    [[nodiscard]] static RtGiStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_gi.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 rtao_rays{0u};
        u32 traced_rays_med{0u};
        u32 traced_rays_high{0u};
        u32 fused_reused_hits{0u};
        u32 fused_gi_primary_rays{0u};
        float peak_gi_luma{0.0f};
        float min_rtao{1.0f};
        float max_rtao{0.0f};
        u64 vram_rtao_only_bytes{0u};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    static constexpr u32 kPyramidMips = 4u;
    // GI queries: 0..1 Pre, 2..3 Trace, 4..5 Temporal, 6..7 ATrous, 8..9 Comp
    static constexpr u32 kGiQueriesPerFrame = 10u;
    // RTAO queries: 0..1 Trace, 2..3 Temporal+ATrous, 4..5 Upsample
    static constexpr u32 kRtaoQueriesPerFrame = 6u;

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
        std::array<vk::UniqueImageView, kPyramidMips> mip_views{};
        vk::ImageLayout layout{vk::ImageLayout::eUndefined};
        vk::Format format{vk::Format::eUndefined};
        u32 width{0u};
        u32 height{0u};
        u32 mip_levels{1u};
        u64 size_bytes{0u};
    };

    struct DeferredItem {
        u64 retire_tick{0u};
        OwnedImage image{};
        OwnedBuffer buffer{};
    };

    struct FrameRingSlot {
        // RT-GI ring resources
        OwnedBuffer trace_ubo{};
        OwnedBuffer denoise_ubo{};
        OwnedBuffer stats_buf{};
        vk::DescriptorSet rad_set0{VK_NULL_HANDLE};
        vk::DescriptorSet trace_set0{VK_NULL_HANDLE};
        vk::DescriptorSet temporal_set0{VK_NULL_HANDLE};
        std::array<vk::DescriptorSet, 3> atrous_set0{};
        vk::DescriptorSet comp_set0{VK_NULL_HANDLE};
        vk::DescriptorSet debug_set0{VK_NULL_HANDLE};
        vk::UniqueQueryPool timing_pool{};
        u64 last_used_tick{0u};
        bool timing_pending{false};

        // Hardware RTAO ring resources
        OwnedBuffer rtao_trace_ubo{};
        OwnedBuffer rtao_denoise_ubo{};
        OwnedBuffer rtao_stats_buf{};
        vk::DescriptorSet rtao_trace_set0{VK_NULL_HANDLE};
        vk::DescriptorSet rtao_temporal_set0{VK_NULL_HANDLE};
        std::array<vk::DescriptorSet, 3> rtao_atrous_set0{};
        vk::UniqueQueryPool rtao_timing_pool{};
        u64 rtao_last_used_tick{0u};
        bool rtao_timing_pending{false};
    };

    bool EnsureInitialized();
    bool EnsurePipelines();
    bool EnsureResolutionSync(u32 width, u32 height);
    bool EnsureRtaoTargets(u32 width, u32 height);
    bool EnsureGiTargets(u32 width, u32 height);
    bool EnsureFusedHitCacheTarget(u32 width, u32 height);
    void ReleaseRtaoOnlyTargets(u64 retire_tick);
    void ReleaseGiOnlyTargets(u64 retire_tick);
    void ReleaseFusedHitCacheTarget(u64 retire_tick);
    bool EnsureFallbackResources();
    void BeginFrameStep(u32 width, u32 height) noexcept;

    [[nodiscard]] vk::Pipeline GetOrCreateCompositePipeline(vk::Format color_format);
    [[nodiscard]] vk::Pipeline GetOrCreateDebugPipeline(vk::Format color_format);

    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                const char* debug_name, bool host_visible = true);
    [[nodiscard]] OwnedImage CreateOwnedImage(u32 width, u32 height, u32 mips, vk::Format fmt,
                                              const char* debug_name,
                                              vk::ImageUsageFlags extra_usage = {});
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void DestroyOwnedImageNow(OwnedImage& im) noexcept;
    void RetireImageDeferred(u64 retire_tick, OwnedImage& im);
    void RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b);
    void DrainDeferredDeletions(bool force_all);
    void PollCompletedTimings();
    void PublishStats() const noexcept;

    [[nodiscard]] bool ComputeHistoryValid(const CameraMotion::SsrCameraSnapshot& cam,
                                           u32 width, u32 height,
                                           float out_reproject[12],
                                           float& out_cam_speed) noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    VkRtAccelManager& rt_accel_;
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};

    bool hw_supported_{false};
    bool initialized_{false};
    bool init_failed_{false};
    bool pipes_ready_{false};

    bool ran_this_frame_{false};
    bool rtao_ran_this_frame_{false};
    bool rtao_fused_this_frame_{false};
    int rtao_fused_mode_{0};
    bool frame_step_begun_{false};

    u32 alloc_w_{0u};
    u32 alloc_h_{0u};
    u32 half_w_{0u};
    u32 half_h_{0u};
    u32 frame_idx_{0u};
    u32 gi_ring_idx_{0u};
    u32 rtao_ring_idx_{0u};
    u32 gbuf_slot_{0u};
    u32 gi_hist_slot_{0u};
    u32 rtao_hist_slot_{0u};

    bool gbuf_targets_primed_{false};
    bool rtao_targets_primed_{false};
    bool gi_targets_primed_{false};

    bool has_prev_cam_{false};
    bool cur_frame_cam_captured_{false};
    CameraMotion::SsrCameraSnapshot prev_cam_{};
    CameraMotion::SsrCameraSnapshot cur_frame_cam_{};

    vk::ImageView last_depth_view_{VK_NULL_HANDLE};
    vk::ImageLayout last_depth_layout_{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView last_rtao_depth_view_{VK_NULL_HANDLE};
    vk::ImageLayout last_rtao_depth_layout_{vk::ImageLayout::eShaderReadOnlyOptimal};

    vk::UniqueSampler samp_point_;
    vk::UniqueSampler samp_linear_;

    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorSetLayout rad_set0_dsl_;
    vk::UniqueDescriptorSetLayout trace_set0_dsl_;
    vk::UniqueDescriptorSetLayout temporal_set0_dsl_;
    vk::UniqueDescriptorSetLayout atrous_set0_dsl_;
    vk::UniqueDescriptorSetLayout comp_set0_dsl_;
    vk::UniqueDescriptorSetLayout debug_set0_dsl_;
    vk::UniqueDescriptorSetLayout rtao_trace_set0_dsl_;
    vk::UniqueDescriptorSetLayout rtao_temporal_set0_dsl_;
    vk::UniqueDescriptorSetLayout rtao_atrous_set0_dsl_;
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_;

    vk::UniqueDescriptorPool desc_pool_;
    vk::UniqueDescriptorPool fallback_set2_pool_;
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};

    vk::UniquePipelineLayout rad_pipe_layout_;
    vk::UniquePipelineLayout trace_pipe_layout_;
    vk::UniquePipelineLayout temporal_pipe_layout_;
    vk::UniquePipelineLayout atrous_pipe_layout_;
    vk::UniquePipelineLayout comp_pipe_layout_;
    vk::UniquePipelineLayout debug_pipe_layout_;
    vk::UniquePipelineLayout rtao_trace_pipe_layout_;
    vk::UniquePipelineLayout rtao_temporal_pipe_layout_;
    vk::UniquePipelineLayout rtao_atrous_pipe_layout_;

    vk::UniquePipeline rad_pipe_;
    vk::UniquePipeline trace_pipe_;
    vk::UniquePipeline temporal_pipe_;
    vk::UniquePipeline atrous_pipe_;
    vk::UniquePipeline rtao_trace_pipe_;
    vk::UniquePipeline rtao_trace_fused_pipe_;
    vk::UniquePipeline rtao_temporal_pipe_;
    vk::UniquePipeline rtao_atrous_pipe_;

    vk::UniqueShaderModule comp_vs_;
    vk::UniqueShaderModule comp_fs_;
    vk::UniqueShaderModule debug_fs_;
    std::unordered_map<vk::Format, vk::UniquePipeline> comp_pipes_;
    std::unordered_map<vk::Format, vk::UniquePipeline> debug_pipes_;

    // Half-res packed G-Buffer for RT-GI (`R32Uint` x 3 = 10.55 MiB @ 1440p, allocated ONLY when GI on!).
    OwnedImage gi_gbuf_raw_{};
    std::array<OwnedImage, 2> gi_gbuf_{};

    // Full-Res Checkerboard Hardware RTAO targets (`49.22 MiB` @ 1440p, allocated ONLY when RTAO on!).
    std::array<OwnedImage, 2> rtao_gbuf_{}; // Full-Res R32Uint x 2 (z16 | ox8 | oy8)
    OwnedImage rtao_raw_{};                 // Full-Res R8Unorm
    std::array<OwnedImage, 2> rtao_hist_{}; // Full-Res R16Uint x 2 (12-bit AO | 4-bit len)
    OwnedImage rtao_ping_{};                // Full-Res R8Unorm

    // Fused RTAO -> RT-GI 64-bit hit cache (`RG32Uint` = 7.03 MiB @ 1440p, allocated ONLY when both on!).
    OwnedImage gi_hit_cache_{};

    // Hardware RT-GI targets (`~33.75 MiB` @ 1440p, 100% 16-bit `RGBA16F` history!).
    OwnedImage rad_pyramid_{};
    OwnedImage gi_raw_{};
    std::array<OwnedImage, 2> gi_hist_{};
    std::array<OwnedImage, 2> gi_moments_{};
    OwnedImage gi_ping_{};
    OwnedImage gi_src_mask_{};

    // Tiny fallback resources for empty Bindless Set 2 / null lights / unused debug/fused bindings.
    OwnedBuffer dummy_ssbo_{};
    OwnedBuffer dummy_meta_buf_{};
    VideoCore::HostImage fallback_tex_img_{};
    vk::UniqueImageView fallback_tex_view_;
    OwnedImage dummy_rg32ui_ro_{};
    OwnedImage dummy_rg32ui_rw_{};
    OwnedImage dummy_r8ui_ro_{};
    OwnedImage dummy_r16f_ro_{};

    std::array<FrameRingSlot, kFramesInFlight> ring_{};
    std::deque<DeferredItem> deferred_free_{};

    u64 total_vram_bytes_{0u};
    RtGiStatsSnapshot stats_{};
};

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Hardware RTAO + Art-Direction-Preserving Hardware RT-GI
// (`VK_KHR_ray_query`).
//
// Owns:
//   - Half-res firefly-clamped pre-VFX HDR radiance SPD (4 mips `B10G11R11F`) + half-res packed
//     G-Buffer (`R32Uint`: `z15 | oct_n12`) (`rt_gi_rad_spd.comp`)
//   - `Set 0 -> Set 1 -> Set 2` cosine-hemisphere Hardware RT-GI + World-Space RTAO tracer
//     (`rt_gi_trace.comp`: Smart Screen-Space HDR Reuse + 360-deg Bindless Albedo & 48-light
//     LDS off-screen shading + live GPARAM sky dome; High adds 2nd 2.4m RTAO ray & Moon shadow ray)
//   - Half-res checkerboard bilateral fill + 100% 16-bit FP16 temporal accumulation (`RGBA16F` x 2)
//     + luminance moments (`RG16F` x 2) (`rt_gi_temporal.comp`)
//   - 3-pass variance-guided edge-stopping A-Trous (`step = 1, 2, 4`, `rt_gi_atrous.comp`)
//   - Full-res 4-tap depth+normal joint-bilateral upsample & single-pass multiplicative-RTAO +
//     additive-GI composite onto pre-VFX HDR with Hero Readability Fill (`rt_gi_composite.frag`)
//   - Developer Debug View blit (`rt_gi_debug_blit.frag`: GI Only / RTAO Only / Split AO|GI)
//   - Strictly 0 `OpImageFetch`, batched `pipelineBarrier2`, `<= 64 MiB` VRAM @ 1440p (`~50.4 MiB`),
//     and strictly `0.00 ms / 0 B` VRAM when `Off`.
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

struct RtGiFrameInputs {
    vk::ImageView g0_view{};
    vk::ImageLayout g0_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView g2_view{};
    vk::ImageLayout g2_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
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

    /// Resets per-frame execution latch.
    void OnFrameStart() noexcept;

    /// Drains deferred deletions and frees 100% of VRAM (`0 B`) when `RT GI & AO = Off`.
    void ProcessFrameMaintenance();

    /// Releases all target images, UBOs, descriptor pools, and query pools cleanly via
    /// `gpu_timeline`. Pass `wait_idle = true` strictly on shutdown or unit tests.
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Executes full Stage 3C+3D RTAO + RT-GI pipeline onto `hdr_image` (or reduced `proxy_img`)
    /// right after `ps_32e47788` (`GXLightComposite`), superseding screen-space `SSGI`.
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtGiFrameInputs& in, int mode,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u);

    /// Renders `RT GI & AO Debug View` (`2` GI Irradiance, `3` RTAO Only, `4` Split AO|GI)
    /// onto `hdr_rt_view` inside `NativePostFx` (proxy-res & HDR10 safe).
    [[nodiscard]] bool ExecuteDebugBlit(u32 debug_mode, float intensity, vk::Format hdr_format,
                                        vk::ImageView hdr_rt_view, vk::Image proxy_img,
                                        vk::ImageLayout proxy_restore_layout, u32 width,
                                        u32 height);

    [[nodiscard]] bool ExecutedThisFrame() const noexcept { return ran_this_frame_; }
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, God Menu & `[AB-SNAPSHOT]`.
    [[nodiscard]] static RtGiStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_gi.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 traced_rays_med{0u};
        u32 traced_rays_high{0u};
        float peak_gi_luma{0.0f};
        float min_rtao{1.0f};
        float max_rtao{0.0f};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    static constexpr u32 kPyramidMips = 4u;
    // 0..1 Pre, 2..3 Trace, 4..5 Temporal, 6..7 ATrous, 8..9 Comp
    static constexpr u32 kQueriesPerFrame = 10u;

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
        bool static_desc_written{false};
    };

    bool EnsureInitialized();
    bool EnsurePipelines();
    bool EnsureTargets(u32 width, u32 height);
    bool EnsureFallbackSet2();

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

    u32 alloc_w_{0u};
    u32 alloc_h_{0u};
    u32 half_w_{0u};
    u32 half_h_{0u};
    u32 frame_idx_{0u};
    u32 ring_idx_{0u};
    u32 hist_slot_{0u};
    bool targets_primed_{false};
    bool has_prev_cam_{false};
    CameraMotion::SsrCameraSnapshot prev_cam_{};

    vk::ImageView last_depth_view_{VK_NULL_HANDLE};
    vk::ImageLayout last_depth_layout_{vk::ImageLayout::eShaderReadOnlyOptimal};

    vk::UniqueSampler samp_point_;
    vk::UniqueSampler samp_linear_;

    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorSetLayout rad_set0_dsl_;
    vk::UniqueDescriptorSetLayout trace_set0_dsl_;
    vk::UniqueDescriptorSetLayout temporal_set0_dsl_;
    vk::UniqueDescriptorSetLayout atrous_set0_dsl_;
    vk::UniqueDescriptorSetLayout comp_set0_dsl_;
    vk::UniqueDescriptorSetLayout debug_set0_dsl_;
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

    vk::UniquePipeline rad_pipe_;
    vk::UniquePipeline trace_pipe_;
    vk::UniquePipeline temporal_pipe_;
    vk::UniquePipeline atrous_pipe_;

    vk::UniqueShaderModule comp_vs_;
    vk::UniqueShaderModule comp_fs_;
    vk::UniqueShaderModule debug_fs_;
    std::unordered_map<vk::Format, vk::UniquePipeline> comp_pipes_;
    std::unordered_map<vk::Format, vk::UniquePipeline> debug_pipes_;

    // Half-res owned GPU images (`~50.4 MiB` total at 2560x1440, strictly <= 64 MiB).
    OwnedImage rad_pyramid_{};
    OwnedImage gi_raw_{};
    std::array<OwnedImage, 2> gi_hist_{};
    std::array<OwnedImage, 2> gi_moments_{};
    OwnedImage gi_gbuf_raw_{};
    std::array<OwnedImage, 2> gi_gbuf_{};
    OwnedImage gi_ping_{};

    // Tiny fallback resources for empty Bindless Set 2 / null lights / null CBs.
    OwnedBuffer dummy_ssbo_{};
    OwnedBuffer dummy_meta_buf_{};
    VideoCore::HostImage fallback_tex_img_{};
    vk::UniqueImageView fallback_tex_view_;

    std::array<FrameRingSlot, kFramesInFlight> ring_{};
    std::deque<DeferredItem> deferred_free_{};

    u64 total_vram_bytes_{0u};
    RtGiStatsSnapshot stats_{};
};

} // namespace Vulkan

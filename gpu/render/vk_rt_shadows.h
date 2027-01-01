// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3A (v1.3.9-beta): Hardware Ray-Traced Shadows (`VK_KHR_ray_query`) + SVGF Denoiser.
//
// Owns:
//   - Hybrid CSM + Hardware RT Moon directional soft shadows (`rt_shadows_moon.comp`) feeding
//     directly into `csm_normal_shadow.frag` (binding 8) with seamless 172..190 m CSM cross-fade.
//   - Lightweight demodulated local point & spot soft RT shadows (`rt_shadows_local.comp`)
//     evaluating all `kClusterLightFlagRtShadow` lights in each pixel's 3D cluster and feeding
//     denoised visibility (`RG8Unorm`) directly into `clustered_lights_shade.frag`.
//   - Unified scalar contact-hardening SVGF spatiotemporal denoiser (`rt_shadows_temporal.comp` +
//     5-tap rotated `rt_shadows_atrous.comp`) with 100% 16-bit FP16 history (`RG16F`), `R32Uint`
//     packed G-Buffer history (`140.6 MiB` total VRAM at 2560x1440), batched `pipelineBarrier2`,
//     granular per-subpass timestamps, and strictly `0 OpImageFetch`.
//   - Strictly `0.00 ms` and `0 B` VRAM when `RT Shadows = Off` (lazy init on first active frame,
//     full `gpu_timeline`-gated VRAM reclamation via `ReleaseDisabledTargets()`).
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <string>
#include <vector>

#include "common/types.h"
#include "render/rt_shadows_types.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class BindlessRegistry;
class Instance;
class PipelineCache;
class Scheduler;
class VkClusteredLightPass;
class VkRtAccelManager;

struct RtShadowsMoonInputs {
    vk::DescriptorBufferInfo ssbo1_info{}; ///< cbPerScene (`InvProj` + 4 `M_clip2csm`)
    vk::DescriptorBufferInfo ssbo2_info{}; ///< cbSceneParam (`FC_MatrixView` + `FC_MatrixProj` + fade)
    u32 b0_dword_offset{0u};
    u32 b1_dword_offset{0u};
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView csm_atlas_view{};
    vk::ImageLayout csm_atlas_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    u32 csm_atlas_width{4096u};
    vk::ImageView csm_dyn_view{};
    u32 csm_dyn_mask{0u};
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    u32 width{0u};
    u32 height{0u};
    bool y_flip{true};
    CameraMotion::SsrCameraSnapshot cam{};
};

struct RtShadowsLocalInputs {
    vk::DescriptorBufferInfo ssbo1_info{}; ///< cbSceneParam of `ps_3fe9e964` (`InvProj` + `View 3x3`)
    u32 d0_dword_offset{0u};
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView mat_view{};
    vk::ImageLayout mat_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    u32 width{0u};
    u32 height{0u};
    bool y_flip{true};
    CameraMotion::SsrCameraSnapshot cam{};
};

class VkRtShadowsPass {
public:
    VkRtShadowsPass(const Instance& instance, Scheduler& scheduler, VkRtAccelManager& rt_accel,
                    BindlessRegistry* bindless = nullptr, PipelineCache* pipeline_cache = nullptr);
    ~VkRtShadowsPass();

    VkRtShadowsPass(const VkRtShadowsPass&) = delete;
    VkRtShadowsPass& operator=(const VkRtShadowsPass&) = delete;

    /// Resets per-frame execution latches & advances history ping-pong when active.
    void OnFrameStart() noexcept;

    /// Drains deferred deletions and reclaims 100% of VRAM (`0 B`) when `RT Shadows = Off`.
    void ProcessFrameMaintenance();

    /// Releases all target images, UBO buffers, descriptor pools, and query pools cleanly via
    /// `gpu_timeline`. Pass `wait_idle = true` strictly on shutdown or unit tests.
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Traces Hybrid CSM+RT Moon shadows + runs SVGF temporal & A-Trous denoiser cleanly outside
    /// any RenderPass. Returns `true` iff `MoonVisView()` is ready in `eShaderReadOnlyOptimal`.
    [[nodiscard]] bool ExecuteMoonShadows(const RtShadowsMoonInputs& in);

    /// Traces Local Point/Spot RT shadows + runs SVGF temporal & A-Trous denoiser cleanly outside
    /// any RenderPass. Returns `true` iff `LocalVisView()` is ready in `eShaderReadOnlyOptimal`.
    [[nodiscard]] bool ExecuteLocalShadows(const RtShadowsLocalInputs& in,
                                           const VkClusteredLightPass& clustered);

    /// Current frame's ready denoised outputs (`RG8Unorm` `.r = vis`, null when Off or skipped).
    [[nodiscard]] vk::ImageView MoonVisView() const noexcept;
    [[nodiscard]] vk::ImageView LocalVisView() const noexcept;
    [[nodiscard]] bool MoonReadyThisFrame() const noexcept { return moon_ran_this_frame_; }
    [[nodiscard]] bool LocalReadyThisFrame() const noexcept { return local_ran_this_frame_; }

    /// Exact live VRAM footprint across all owned RT Shadows images & buffers (`0 B` when Off).
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, God Menu & `[AB-SNAPSHOT]`.
    [[nodiscard]] static RtShadowsStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_shadows.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        float occluded_vis{1.0f};
        float lit_vis{0.0f};
        float temporal_occluded_vis{1.0f};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    static constexpr u32 kDenoiseUboStride = 256u; // >= max minUniformBufferOffsetAlignment
    static constexpr u32 kDenoiseSlotsPerFrame = 8u; // 0..3 Moon (temp+3 atrous), 4..7 Local
    static constexpr u32 kQueriesPerFrame = 16u;     // 0..7 Moon, 8..15 Local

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
        vk::ImageAspectFlags aspect{vk::ImageAspectFlagBits::eColor};
        u32 width{0u};
        u32 height{0u};
        u64 size_bytes{0u};
    };

    struct ImageTransitionSpec {
        OwnedImage* image{nullptr};
        vk::ImageLayout new_layout{vk::ImageLayout::eUndefined};
        vk::PipelineStageFlags2 dst_stage{vk::PipelineStageFlagBits2::eComputeShader};
        vk::AccessFlags2 dst_access{vk::AccessFlagBits2::eShaderRead};
    };

    struct DeferredItem {
        u64 retire_tick{0u};
        OwnedImage image{};
        OwnedBuffer buffer{};
    };

    struct FrameRingSlot {
        OwnedBuffer moon_ubo{};
        OwnedBuffer local_ubo{};
        OwnedBuffer denoise_ubo{}; // 8 x 256 B sub-allocations
        vk::DescriptorSet moon_set0{VK_NULL_HANDLE};
        vk::DescriptorSet local_set0{VK_NULL_HANDLE};
        vk::DescriptorSet temporal_moon_set0{VK_NULL_HANDLE};
        vk::DescriptorSet temporal_local_set0{VK_NULL_HANDLE};
        std::array<vk::DescriptorSet, 3> atrous_moon_set0{};
        std::array<vk::DescriptorSet, 3> atrous_local_set0{};
        vk::UniqueQueryPool timing_pool{};
        u64 last_used_tick{0u};
        bool timing_pending{false};
        bool timing_has_moon{false};
        bool timing_has_local{false};
        u32 rt_local_lights{0u};
        u32 cubemaps_bypassed{0u};
    };

    bool EnsureInitialized();
    bool EnsurePipelines();
    bool EnsureTargets(u32 width, u32 height);
    bool EnsureLocalTargets(u32 width, u32 height);
    void ReleaseLocalTargets();
    bool EnsureFallbackSet2();

    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                const char* debug_name);
    [[nodiscard]] OwnedImage CreateOwnedImage(u32 width, u32 height, vk::Format fmt,
                                              const char* debug_name,
                                              vk::ImageUsageFlags extra_usage = {});
    [[nodiscard]] OwnedImage CreateOwnedDepthDummy(const char* debug_name);
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void DestroyOwnedImageNow(OwnedImage& im) noexcept;
    void RetireImageDeferred(u64 retire_tick, OwnedImage& im);
    void RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b);
    void DrainDeferredDeletions(bool force_all);
    void PollCompletedTimings();
    void PublishStats() const noexcept;

    [[nodiscard]] bool ComputeHistoryValid(const CameraMotion::SsrCameraSnapshot& cam,
                                           u32 width, u32 height) const noexcept;
    void FillDenoiseUboBase(RtShadowsDenoiseUbo& ubo, const CameraMotion::SsrCameraSnapshot& cam,
                            u32 width, u32 height, bool hist_valid, bool y_flip) const noexcept;
    void WriteDenoiseUboSlot(FrameRingSlot& slot, u32 sub_slot, const RtShadowsDenoiseUbo& ubo);

    static void TransitionImage(vk::CommandBuffer cmdbuf, OwnedImage& im, vk::ImageLayout new_layout,
                                vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access);
    static void BatchTransitionImages(vk::CommandBuffer cmdbuf,
                                      std::initializer_list<ImageTransitionSpec> specs,
                                      const vk::MemoryBarrier2* mem_bar = nullptr);

    const Instance& instance_;
    Scheduler& scheduler_;
    VkRtAccelManager& rt_accel_;
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};

    bool hw_supported_{false};
    bool initialized_{false};
    bool pipes_ready_{false};
    bool was_active_{false};
    double timestamp_period_ns_{1.0};

    vk::UniqueSampler samp_point_;
    vk::UniqueSampler samp_linear_;
    vk::UniqueSampler samp_shadow_;

    vk::UniqueDescriptorSetLayout moon_set0_dsl_;
    vk::UniqueDescriptorSetLayout local_set0_dsl_;
    vk::UniqueDescriptorSetLayout temporal_set0_dsl_;
    vk::UniqueDescriptorSetLayout atrous_set0_dsl_;
    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorPool desc_pool_;
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};

    // Minimal fallback Set 2 when BindlessRegistry is unavailable (standalone GPU tests).
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_;
    vk::UniqueDescriptorPool fallback_set2_pool_;
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};
    VideoCore::HostImage fallback_tex_img_{};
    vk::UniqueImageView fallback_tex_view_;
    vk::UniqueSampler fallback_sampler_;
    OwnedBuffer fallback_mat_buf_{};

    vk::UniquePipelineLayout moon_pipe_layout_;
    vk::UniquePipelineLayout local_pipe_layout_;
    vk::UniquePipelineLayout temporal_pipe_layout_;
    vk::UniquePipelineLayout atrous_pipe_layout_;
    vk::UniquePipeline moon_pipeline_;
    vk::UniquePipeline local_pipeline_;
    vk::UniquePipeline temporal_pipeline_;
    vk::UniquePipeline atrous_pipeline_;

    // Frame-in-flight ring (4 slots)
    std::array<FrameRingSlot, kFramesInFlight> ring_{};
    u32 ring_cursor_{0u};
    u32 active_ring_slot_{0u};
    bool ring_slot_selected_this_frame_{false};

    // Screen-resolution targets (lazily allocated, 40 B/px = 140.6 MiB at 1440p, 0 B when Off)
    u32 target_w_{0u};
    u32 target_h_{0u};
    OwnedImage moon_raw_{};                // RG8Unorm (2 B/px)
    std::array<OwnedImage, 2> moon_hist_{};// RG16F    (4 B/px x2 — 16-bit FP16 history!)
    std::array<OwnedImage, 2> moon_meta_{};// RG8Unorm (2 B/px x2 — hit_t, hist_len/32)
    OwnedImage moon_atrous_{};             // RG8Unorm (2 B/px)
    OwnedImage local_raw_{};               // RG8Unorm (2 B/px)
    std::array<OwnedImage, 2> local_hist_{};// RG16F   (4 B/px x2 — 16-bit FP16 history!)
    std::array<OwnedImage, 2> local_meta_{};// RG8Unorm (2 B/px x2 — hit_t, hist_len/32)
    OwnedImage local_atrous_{};            // RG8Unorm (2 B/px)
    std::array<OwnedImage, 2> gbuf_hist_{};// R32Uint  (4 B/px x2 — fp16 z | snorm8x2 oct_n)
    OwnedImage dummy_r32u_{};              // 1x1 R32Uint
    OwnedImage dummy_csm_depth_{};         // 1x1 D32Sfloat (sampler2DShadow fallback)
    OwnedBuffer dummy_ssbo_{};

    // Temporal history state
    u32 hist_curr_{0u};
    bool moon_hist_primed_{false};
    bool local_hist_primed_{false};
    bool gbuf_hist_primed_{false};
    bool gbuf_written_this_frame_{false};
    bool moon_ran_this_frame_{false};
    bool local_ran_this_frame_{false};
    bool any_ran_this_frame_{false};
    u32 frame_idx_{0u};
    CameraMotion::SsrCameraSnapshot prev_cam_{};
    CameraMotion::SsrCameraSnapshot cur_cam_{};
    bool has_prev_cam_{false};
    bool cur_cam_captured_{false};
    u64 last_submit_tick_{0u};

    // Deferred deletion queue strictly gated by `scheduler_.IsFree(retire_tick)`
    std::deque<DeferredItem> deferred_items_;
    u64 total_vram_bytes_{0u};

    RtShadowsStatsSnapshot stats_{};
};

} // namespace Vulkan

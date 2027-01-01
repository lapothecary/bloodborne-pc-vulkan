// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3B (v1.3.9-beta): Hardware Ray-Traced Reflections (`VK_KHR_ray_query` + Hybrid Hi-Z SSR).
//
// Owns:
//   - Single-pass 4-mip Min-Z Hi-Z pyramid + 16x16 glossy tile classifier (`rt_refl_hiz.comp`)
//   - Single-pass 4-mip firefly-clamped pre-VFX HDR radiance pyramid (`rt_refl_rad_spd.comp`)
//   - `Set 0 -> Set 1 -> Set 2` Hybrid SSR + Hardware RT reflection tracer (`rt_refl_trace.comp`)
//     with Smart Screen-Space HDR Reuse, off-screen Bindless Albedo + Local Lights + Moon Shadow,
//     and live Gothic sky/Moon miss shading
//   - 2x1 checkerboard bilateral reconstruction + Parallax-Correct Virtual Reflection Point
//     reprojection in 100% 16-bit FP16 history (`RGBA16F`: `.rgb = refl, .a = hit_dist_m`) with
//     `R32Uint` packed G-Buffer (`rt_refl_temporal.comp`)
//   - Roughness-adaptive 3x3 edge-stopping A-Trous writing back into `refl_raw_` (`B10G11R11F`)
//     (`rt_refl_atrous.comp`) -> exact 118.4 MiB (<= 120 MiB) total VRAM at 2560x1440
//   - Energy-conserving Bloodborne PBR signed additive delta composite (`rt_refl_composite.frag`)
//   - Developer Debug View blit (`rt_refl_debug_blit.frag`)
//   - Strictly 0 `OpImageFetch`, batched `pipelineBarrier2`, and 0.00 ms / 0 B VRAM when Off.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>

#include "common/types.h"
#include "render/rt_reflections_types.h"
#include "render/vk_native_ssr.h"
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

struct RtReflectionsFrameInputs {
    NativeSsrInputs ssr{}; ///< G-Buffer views/layouts + `ps_3fe9e964` SSBOs (`d0`/`d1`)
    vk::ImageView g0_view{};
    vk::ImageLayout g0_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    vk::DescriptorBufferInfo dir_ssbo_info{}; ///< Live `ps_d92266b9` directional Moon/fill table
    u32 dir_d0_dword_offset{0u};
    bool dir_valid{false};
    vk::DescriptorBufferInfo fog_ssbo_info{}; ///< Live `ps_32e47788` GPARAM fog/sky tint table
    u32 fog_d0_dword_offset{0u};
    bool fog_valid{false};
    const VkClusteredLightPass* clustered_lights{nullptr};
    bool spec_ao_on{false};
    CameraMotion::SsrCameraSnapshot cam{};
};

class VkRtReflectionsPass {
public:
    VkRtReflectionsPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        VkRtAccelManager& rt_accel, BindlessRegistry* bindless = nullptr,
                        PipelineCache* pipeline_cache = nullptr);
    ~VkRtReflectionsPass();

    VkRtReflectionsPass(const VkRtReflectionsPass&) = delete;
    VkRtReflectionsPass& operator=(const VkRtReflectionsPass&) = delete;

    /// Resets per-frame execution latches & advances history ping-pong when active.
    void OnFrameStart() noexcept;

    /// Drains deferred deletions and reclaims 100% of VRAM (`0 B`) when `RT Reflections = Off`.
    void ProcessFrameMaintenance();

    /// Releases all target images, UBOs, descriptor pools, and query pools cleanly via
    /// `gpu_timeline`. Pass `wait_idle = true` strictly on shutdown or unit tests.
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Executes full Stage 3B RT Reflections pipeline onto `hdr_image` (or reduced `proxy_img`)
    /// right after `ps_32e47788` (`GXLightComposite`), strictly outside any RenderPass.
    /// Returns `true` iff reflections were traced, denoised, and composited this frame.
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtReflectionsFrameInputs& in, int mode,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u);

    /// Renders `RT Reflections Debug View` (`debug_mode == 2` Reflections Only, `3` Hit Distance &
    /// Fallback Mask) onto `hdr_rt_view` inside `NativePostFx` (proxy-res & HDR10 safe).
    [[nodiscard]] bool ExecuteDebugBlit(u32 debug_mode, vk::Format hdr_format,
                                        vk::ImageView hdr_rt_view, vk::Image proxy_img,
                                        vk::ImageLayout proxy_restore_layout, u32 width,
                                        u32 height);

    /// Captures pure-sky HDR pixels (`#233` Moon, Blood Moon & night clouds) at quarter-res
    /// (`640x360`, 3 mips, `B10G11R11F`) right after Bloodborne's Skybox/Moon forward passes and
    /// before Bloom/Tonemap/DebugBlit, using our pre-skybox `hiz_pyramid_` (`d >= 0.99995`) so
    /// foreground geometry & blood VFX never bleed into next-frame sky reflections.
    void CapturePostSkyboxSky(vk::ImageView post_hdr_view, vk::ImageLayout post_hdr_layout,
                              u32 width, u32 height);

    /// Current frame's denoised reflection view (`B10G11R11F` in `eShaderReadOnlyOptimal`) —
    /// also exposed as the clean Stage 3B Iter 2 hook point for forward water (`#93` `e3021062`).
    [[nodiscard]] vk::ImageView FinalReflView() const noexcept;
    /// Current frame's reflection history view (`RGBA16F` in `eShaderReadOnlyOptimal`, `.a = world hit distance`).
    [[nodiscard]] vk::ImageView SpecularHitDistView() const noexcept;
    [[nodiscard]] bool ExecutedThisFrame() const noexcept { return ran_this_frame_; }

    /// Exact live VRAM footprint across all owned RT Reflections images & buffers (`0 B` when Off).
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, God Menu & `[AB-SNAPSHOT]`.
    [[nodiscard]] static RtReflStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_reflections.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 rt_rays_high{0u};
        u32 ssr_hits_medium{0u};
        float peak_refl_luma{0.0f};
        float peak_hit_dist_m{0.0f};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    static constexpr u32 kPyramidMips = 4u;
    static constexpr u32 kSkyMips = 3u;
    // 0..1 Pre, 2..3 SSR, 4..5 TraceOpaque, 6..7 TraceCutout, 8..9 ShadeOff, 10..11 Temp, 12..13 AT, 14..15 Comp
    static constexpr u32 kQueriesPerFrame = 16u;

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
        OwnedBuffer trace_ubo{};
        OwnedBuffer denoise_ubo{};
        OwnedBuffer stats_buf{}; // 32 B atomic ray counters read back on ring slot reuse
        vk::DescriptorSet hiz_set0{VK_NULL_HANDLE};
        vk::DescriptorSet rad_set0{VK_NULL_HANDLE};
        vk::DescriptorSet prep_set0{VK_NULL_HANDLE};
        vk::DescriptorSet ssr_set0{VK_NULL_HANDLE};
        vk::DescriptorSet trace_set0{VK_NULL_HANDLE};
        vk::DescriptorSet shade_set0{VK_NULL_HANDLE};
        vk::DescriptorSet temporal_set0{VK_NULL_HANDLE};
        vk::DescriptorSet atrous_set0{VK_NULL_HANDLE};
        vk::DescriptorSet comp_set0{VK_NULL_HANDLE};
        vk::DescriptorSet debug_set0{VK_NULL_HANDLE};
        vk::DescriptorSet sky_cap_set0{VK_NULL_HANDLE};
        vk::UniqueQueryPool timing_pool{};
        u64 last_used_tick{0u};
        bool timing_pending{false};
        bool hybrid_ssr{false};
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
    void BatchTransitionImages(vk::CommandBuffer cmdbuf,
                               std::initializer_list<ImageTransitionSpec> specs);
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
    u32 tile_w_{0u};
    u32 tile_h_{0u};
    u32 ray_list_cap_{0u};
    u32 off_hit_cap_{0u};
    u32 frame_idx_{0u};
    u32 ring_cursor_{0u};
    u32 hist_slot_{0u};
    bool targets_primed_{false};
    bool has_prev_cam_{false};
    CameraMotion::SsrCameraSnapshot prev_cam_{};
    bool prev_sky_valid_{false};
    CameraMotion::SsrCameraSnapshot sky_cam_{};

    u64 total_vram_bytes_{0u};
    RtReflStatsSnapshot stats_{};
    std::deque<DeferredItem> deferred_free_{};

    vk::UniqueSampler samp_point_{};
    vk::UniqueSampler samp_linear_{};
    vk::UniqueDescriptorPool desc_pool_{};

    // Fallback Set 2 + dummy SSBO for zero-bindless / zero-light / unit-test paths
    VideoCore::HostImage fallback_tex_img_{};
    vk::UniqueImageView fallback_tex_view_{};
    vk::UniqueSampler fallback_sampler_{};
    OwnedBuffer fallback_mat_buf_{};
    OwnedBuffer dummy_ssbo_{};
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_{};
    vk::UniqueDescriptorPool fallback_set2_pool_{};
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};

    // Set layouts, pipeline layouts & pipelines (strict Set 0 -> Set 1 -> Set 2 contract!)
    vk::UniqueDescriptorSetLayout empty_set1_dsl_{};
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};
    vk::UniqueDescriptorSetLayout hiz_set0_dsl_{};
    vk::UniqueDescriptorSetLayout rad_set0_dsl_{};
    vk::UniqueDescriptorSetLayout prep_set0_dsl_{};
    vk::UniqueDescriptorSetLayout ssr_set0_dsl_{};
    vk::UniqueDescriptorSetLayout trace_set0_dsl_{};
    vk::UniqueDescriptorSetLayout shade_set0_dsl_{};
    vk::UniqueDescriptorSetLayout temporal_set0_dsl_{};
    vk::UniqueDescriptorSetLayout atrous_set0_dsl_{};
    vk::UniqueDescriptorSetLayout comp_set0_dsl_{};
    vk::UniqueDescriptorSetLayout debug_set0_dsl_{};
    vk::UniqueDescriptorSetLayout sky_cap_set0_dsl_{};

    vk::UniquePipelineLayout hiz_pipe_layout_{};
    vk::UniquePipelineLayout rad_pipe_layout_{};
    vk::UniquePipelineLayout prep_pipe_layout_{};
    vk::UniquePipelineLayout ssr_pipe_layout_{};
    vk::UniquePipelineLayout trace_pipe_layout_{};
    vk::UniquePipelineLayout shade_pipe_layout_{};
    vk::UniquePipelineLayout temporal_pipe_layout_{};
    vk::UniquePipelineLayout atrous_pipe_layout_{};
    vk::UniquePipelineLayout comp_pipe_layout_{};
    vk::UniquePipelineLayout debug_pipe_layout_{};
    vk::UniquePipelineLayout sky_cap_pipe_layout_{};

    vk::UniquePipeline hiz_pipe_{};
    vk::UniquePipeline rad_pipe_{};
    vk::UniquePipeline prep_pipe_{};
    vk::UniquePipeline ssr_pipe_{};
    vk::UniquePipeline trace_opaque_pipe_{};
    vk::UniquePipeline trace_cutout_pipe_{};
    vk::UniquePipeline shade_pipe_{};
    vk::UniquePipeline temporal_pipe_{};
    vk::UniquePipeline atrous_pipe_{};
    vk::UniquePipeline sky_cap_pipe_{};

    vk::UniqueShaderModule comp_vs_{};
    vk::UniqueShaderModule comp_fs_{};
    vk::UniqueShaderModule debug_fs_{};
    std::unordered_map<vk::Format, vk::UniquePipeline> comp_pipes_{};
    std::unordered_map<vk::Format, vk::UniquePipeline> debug_pipes_{};

    std::array<FrameRingSlot, kFramesInFlight> ring_{};

    // Owned RT Reflections targets (`119.47 MiB` total at 2560x1440, strictly <= 120 MiB!)
    OwnedImage hiz_pyramid_{};  // R16Unorm, half-res 4 mips (conservative Min-Z)
    OwnedImage rad_pyramid_{};  // B10G11R11F, half-res 4 mips
    OwnedImage prev_sky_hdr_{}; // B10G11R11F, quarter-res 3 mips (`#233` Moon/Skybox capture)
    OwnedImage tile_mask_{};    // R8Uint, ceil(w/16) x ceil(h/16)
    OwnedImage refl_raw_{};     // B10G11R11F, full-res (raw trace + final A-Trous output!)
    OwnedImage refl_raw_aux_{}; // R8Uint, half-width checkerboard (2b source tag + 6b log hit_dist)
    std::array<OwnedImage, 2> refl_hist_{}; // RGBA16F x 2 (100% 16-bit FP16 history + hit_dist)
    std::array<OwnedImage, 2> gbuf_hist_{}; // R32Uint x 2 (`z15 | oct_n12 | hist_len5`)

    // Wavefront indirect work-list buffers (device-local, single copy shared across sequential passes)
    OwnedBuffer active_tile_list_{}; // u32[tile_w * tile_h]
    OwnedBuffer rt_ray_list_{};      // u32[ray_list_cap_] (front = Opaque, back = Cutout)
    OwnedBuffer off_hits_{};         // uvec4[off_hit_cap_] (16-byte coalesced OffHitRecord)
    OwnedBuffer indirect_ctrl_{};    // 256 B (VkDispatchIndirectCommand x 4 + atomic counters)
};

} // namespace Vulkan

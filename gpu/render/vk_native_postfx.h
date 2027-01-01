// SPDX-License-Identifier: GPL-2.0-or-later
// Remaster v2: Native Vulkan 1.3 Post-Process pipeline (replaces Yebis2 black-box when enabled).
#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "vulkan/vk_common.h"
#include "cp/cp_packets.h"
#include "textures/image.h"
#include <vk_mem_alloc.h>

namespace VideoCore {
class BufferCache;
class TextureCache;
} // namespace VideoCore

namespace Vulkan {

class AsyncComputeQueue;
class CameraMotion;
class Instance;
class Runtime;
class Scheduler;
class TemporalUpscaler;
class VkRtAccelManager;
class VkRtEmissivePool;
class VkPathTracerPass;
class VkRtRadianceHashGrid;
class VkRtRestirDiPass;
class VkRtGiPass;
class VkRtReflectionsPass;
class VkRtShadowsPass;
class VkVolumetricFog;

class NativePostFx {
public:
    NativePostFx(const Instance& instance, Scheduler& scheduler,
                 VideoCore::TextureCache& texture_cache, VideoCore::BufferCache& buffer_cache,
                 Runtime& runtime, AsyncComputeQueue* async_compute = nullptr);
    ~NativePostFx();

    NativePostFx(const NativePostFx&) = delete;
    NativePostFx& operator=(const NativePostFx&) = delete;

    [[nodiscard]] static bool AsyncBloomEnabled() noexcept;
    [[nodiscard]] static bool PostFxFusionEnabled() noexcept;

    /// Runs the native Vulkan post-process pipeline for a single frame (returns true if rendered).
    /// `live_scene_depth_id`/`live_scene_depth_uid` identify the live hardware `Z_main` depth buffer
    /// (which includes Water Pass `0x1b`/`0x1c` depth writes, unlike FromSoftware's pre-water depth
    /// copy `viewBytes + 0xf48` that leaves skybox depth on Rom's Moonside Lake water).
    bool Execute(const BbCp::DirectVk::NativePostProcessArgs& args, TemporalUpscaler* upscaler,
                 VideoCore::ImageId live_scene_depth_id = {}, u64 live_scene_depth_uid = 0u,
                 const CameraMotion* camera_motion = nullptr, u8 pass2e_fps_q4 = 0u,
                 VkVolumetricFog* volumetric_fog = nullptr,
                 VkRtAccelManager* rt_accel = nullptr,
                 VkRtShadowsPass* rt_shadows = nullptr,
                 VkRtReflectionsPass* rt_reflections = nullptr,
                 VkRtGiPass* rt_gi = nullptr,
                 VkRtEmissivePool* rt_emissive_pool = nullptr,
                 VkRtRestirDiPass* rt_restir_di = nullptr,
                 VkRtRadianceHashGrid* rt_hash_grid = nullptr,
                 VkPathTracerPass* rt_path_tracer = nullptr);

    /// Runs Vulkan 1.3 SSGI v3 (Single-Pass 4-Mip LDS SPD + Real-Normal 24-tap HBIL + 2-Pass
    /// Depth+Normal A-Trous + Pure Additive Upsample) onto `hdr_image` right after `ps_32e47788`.
    void ExecuteHalfResSsgi(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                            vk::ImageView g0_view, vk::ImageView depth_view,
                            vk::ImageView g2_view, vk::ImageView normal_view,
                            const vk::DescriptorBufferInfo& ssbo2_info, u32 d1_dword_offset,
                            vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                            u32 proxy_h = 0u,
                            vk::ImageLayout depth_layout =
                                vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                            vk::ImageLayout g0_layout = vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::ImageLayout g2_layout = vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::ImageLayout normal_layout =
                                vk::ImageLayout::eShaderReadOnlyOptimal);

    /// Releases intermediate VRAM targets for any NativePostFX effects currently disabled in
    /// settings so toggling Bloom / SSGI / Motion Blur / DoF / HDR10 Off reclaims VRAM.
    void ReleaseDisabledTargets();

    /// True Pre-Tonemap FP16 Native HDR10 output handoff from NativePostFX Pass 3 to Presenter.
    struct NativeHdrOutput {
        vk::ImageView hdr_view{};          ///< R16G16B16A16Sfloat linear Rec.709 HDR (1.0 = paper white)
        vk::ImageView pre_hud_view{};      ///< Unorm canonical RGB strictly before Scaleform HUD
        vk::Extent2D extent{};             ///< Extent of native_hdr_img
        vk::Extent2D pre_hud_extent{};     ///< Extent of pre_hud_view (matches Presenter source_size)
        bool valid = false;
        bool had_3d_scene = false;         ///< True whenever NativePostFX rendered a 3D frame this flip
        bool pre_hud_post_processed = false; ///< True when FXAA/SMAA/RCAS/blit ran on pre_hud_view without FP16 HDR AA
        bool native_hdr_aa_applied = false;  ///< True when FP16 FXAA/SMAA ran directly on native_hdr_tex
        bool bgra_export = false;            ///< True when guest LDR color target stores BGRA bytes inside R8G8B8A8
    };
    /// Lock-free fast check (1 relaxed atomic load, 0.000 ms in SDR) for TemporalUpscaler pre-HUD hook.
    [[nodiscard]] bool HasPendingNativeHdr() const noexcept {
        return pending_native_hdr_fast.load(std::memory_order_relaxed);
    }
    /// Reads the pending unclipped FP16 HDR view & extent for native FP16 FXAA/SMAA.
    [[nodiscard]] bool GetPendingNativeHdr(vk::ImageView& out_view, vk::Extent2D& out_extent);
    /// Replaces the pending FP16 HDR view with an FP16 anti-aliased output (bypassing 8-bit AA blend).
    void SetPendingNativeHdrAaView(vk::ImageView aa_hdr_view, vk::Extent2D aa_extent);
    /// Snapshots the finished pre-HUD SDR frame (after FXAA/SMAA/RCAS/blit, right before Scaleform
    /// HUD draws) so pixel-exact HUD isolation works across all AA modes and output resolutions.
    void CapturePreHudSnapshot(vk::Image src_img, vk::ImageLayout src_layout, u32 width, u32 height,
                               vk::Format src_format, bool post_aa_or_rcas);
    /// Consumes and invalidates the current frame's True Pre-Tonemap Native HDR10 output (if any).
    [[nodiscard]] NativeHdrOutput ConsumeNativeHdrOutput();
    /// Clears any pending Native HDR10 output (e.g. on SDR / menu / legacy frames).
    void InvalidateNativeHdrOutput();

private:
    bool EnsureInit();
    bool EnsureBloomPyramid(u32 hdr_w, u32 hdr_h);
    bool EnsureSsgiTargets(u32 hdr_w, u32 hdr_h);
    bool EnsureMotionBlurTargets(u32 hdr_w, u32 hdr_h, bool need_full_color = true);
    bool EnsureDofTargets(u32 hdr_w, u32 hdr_h, bool need_full_color = true);
    bool EnsureFireHazeTarget(u32 hdr_w, u32 hdr_h);
    bool EnsureNativeHdrTargets(u32 out_w, u32 out_h);
    bool EnsurePreHudCopyTarget(u32 out_w, u32 out_h, vk::Format unorm_fmt, bool swap_rb);
    vk::Pipeline GetOrCreateTonemapPipeline(vk::Format color_format);
    vk::Pipeline GetOrCreateTonemapHdrPipeline(vk::Format color_format);
    vk::Pipeline GetOrCreateTonemapFusedPipeline(vk::Format color_format);
    vk::Pipeline GetOrCreateTonemapFusedHdrPipeline(vk::Format color_format);
    vk::Pipeline GetOrCreateSsgiUpsamplePipeline(vk::Format color_format);

    static constexpr u32 kMaxBloomMips = 8u;
    static constexpr u32 kSsgiPyramidMips = 4u;

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    VideoCore::BufferCache& buffer_cache;
    Runtime& runtime;
    AsyncComputeQueue* async_compute = nullptr;

    bool initialized = false;
    bool init_failed = false;
    bool gpu_state_cleared = false;
    bool logged_async_bloom = false;
    bool logged_postfx_fusion = false;

    vk::UniqueSampler linear_sampler;
    vk::UniqueSampler trilinear_sampler;
    vk::UniqueSampler bloom_border_sampler;
    VideoCore::HostImage dummy_lut3d;
    vk::UniqueImageView dummy_lut3d_view;
    VideoCore::HostImage dummy_black_2d;
    vk::UniqueImageView dummy_black_2d_view;

    VideoCore::HostImage bloom_pyramid;
    std::array<vk::UniqueImageView, kMaxBloomMips> bloom_mip_views;
    VideoCore::HostImage bloom_up_pyramid;
    std::array<vk::UniqueImageView, kMaxBloomMips> bloom_up_mip_views;
    std::array<vk::Extent2D, kMaxBloomMips> bloom_mip_extents{};
    u32 bloom_base_w = 0u;
    u32 bloom_base_h = 0u;
    u32 bloom_mip_count = 6u;
    bool bloom_half_res = true;

    VideoCore::HostImage ssgi_rad_pyramid;
    vk::UniqueImageView ssgi_rad_full_view;
    std::array<vk::UniqueImageView, kSsgiPyramidMips> ssgi_rad_mip_views;
    std::array<vk::Extent2D, kSsgiPyramidMips> ssgi_rad_mip_extents{};
    u32 ssgi_rad_mips = 0u;
    VideoCore::HostImage ssgi_raw_img;
    vk::UniqueImageView ssgi_raw_view;
    VideoCore::HostImage ssgi_denoise_img;
    vk::UniqueImageView ssgi_denoise_view;
    VideoCore::HostImage ssgi_norm_img;
    vk::UniqueImageView ssgi_norm_view;
    vk::Extent2D ssgi_half_extent{};

    VideoCore::HostImage mb_vel_img;
    vk::UniqueImageView mb_vel_view;
    vk::Extent2D mb_vel_extent{};
    VideoCore::HostImage mb_tile_max_img;
    vk::UniqueImageView mb_tile_max_view;
    vk::Extent2D mb_tile_extent{};
    VideoCore::HostImage mb_color_img;
    vk::UniqueImageView mb_color_view;
    vk::Extent2D mb_color_extent{};

    VideoCore::HostImage dof_coc_img;
    vk::UniqueImageView dof_coc_view;
    VideoCore::HostImage dof_bokeh_img;
    vk::UniqueImageView dof_bokeh_view;
    vk::Extent2D dof_half_extent{};
    VideoCore::HostImage dof_color_img;
    vk::UniqueImageView dof_color_view;
    vk::Extent2D dof_full_extent{};

    VkBuffer hist_buf = VK_NULL_HANDLE;
    VmaAllocation hist_alloc = VK_NULL_HANDLE;
    VkBuffer exp_state_buf = VK_NULL_HANDLE;
    VmaAllocation exp_state_alloc = VK_NULL_HANDLE;

    vk::UniqueDescriptorSetLayout hist_ds_layout;
    vk::UniquePipelineLayout hist_layout;
    vk::UniquePipeline hist_pipeline;

    vk::UniqueDescriptorSetLayout auto_exp_ds_layout;
    vk::UniquePipelineLayout auto_exp_layout;
    vk::UniquePipeline auto_exp_pipeline;

    vk::UniqueDescriptorSetLayout bloom_down_ds_layout;
    vk::UniquePipelineLayout bloom_down_layout;
    vk::UniquePipeline bloom_down_pipeline;

    vk::UniqueDescriptorSetLayout bloom_up_ds_layout;
    vk::UniquePipelineLayout bloom_up_layout;
    vk::UniquePipeline bloom_up_pipeline;

    vk::UniqueDescriptorSetLayout mb_vel_ds_layout;
    vk::UniquePipelineLayout mb_vel_layout;
    vk::UniquePipeline mb_vel_pipeline;

    vk::UniqueDescriptorSetLayout mb_blur_ds_layout;
    vk::UniquePipelineLayout mb_blur_layout;
    vk::UniquePipeline mb_blur_pipeline;

    vk::UniqueDescriptorSetLayout dof_coc_ds_layout;
    vk::UniquePipelineLayout dof_coc_layout;
    vk::UniquePipeline dof_coc_pipeline;

    vk::UniqueDescriptorSetLayout dof_bokeh_ds_layout;
    vk::UniquePipelineLayout dof_bokeh_layout;
    vk::UniquePipeline dof_bokeh_pipeline;

    vk::UniqueDescriptorSetLayout dof_comp_ds_layout;
    vk::UniquePipelineLayout dof_comp_layout;
    vk::UniquePipeline dof_comp_pipeline;

    vk::UniqueDescriptorSetLayout ssgi_prefilter_ds_layout;
    vk::UniquePipelineLayout ssgi_prefilter_layout;
    vk::UniquePipeline ssgi_prefilter_pipeline;

    vk::UniqueDescriptorSetLayout ssgi_trace_ds_layout;
    vk::UniquePipelineLayout ssgi_trace_layout;
    vk::UniquePipeline ssgi_trace_pipeline;

    vk::UniqueDescriptorSetLayout ssgi_upsample_ds_layout;
    vk::UniquePipelineLayout ssgi_upsample_layout;
    vk::UniqueShaderModule ssgi_upsample_fs;
    std::unordered_map<vk::Format, vk::UniquePipeline> ssgi_upsample_pipelines;

    vk::UniqueDescriptorSetLayout tonemap_ds_layout;
    vk::UniquePipelineLayout tonemap_layout;
    vk::UniqueShaderModule tonemap_vs;
    vk::UniqueShaderModule tonemap_fs;
    vk::UniqueShaderModule tonemap_hdr_fs;
    std::unordered_map<vk::Format, vk::UniquePipeline> tonemap_pipelines;
    std::unordered_map<vk::Format, vk::UniquePipeline> tonemap_hdr_pipelines;

    vk::UniqueDescriptorSetLayout tonemap_fused_ds_layout;
    vk::UniquePipelineLayout tonemap_fused_layout;
    vk::UniqueShaderModule tonemap_fused_fs;
    vk::UniqueShaderModule tonemap_fused_hdr_fs;
    std::unordered_map<vk::Format, vk::UniquePipeline> tonemap_fused_pipelines;
    std::unordered_map<vk::Format, vk::UniquePipeline> tonemap_fused_hdr_pipelines;

    // 3D depth-guarded bonfire / world-fire thermal heat haze (allocated lazily only when visible).
    vk::UniqueDescriptorSetLayout fire_haze_copy_ds_layout;
    vk::UniquePipelineLayout fire_haze_copy_layout;
    vk::UniquePipeline fire_haze_copy_pipeline;
    vk::UniqueDescriptorSetLayout fire_haze_plume_ds_layout;
    vk::UniquePipelineLayout fire_haze_plume_layout;
    vk::UniquePipeline fire_haze_plume_pipeline;
    VideoCore::HostImage fire_haze_hdr;
    vk::UniqueImageView fire_haze_hdr_view;
    vk::Extent2D fire_haze_extent{};
    u64 fire_haze_start_ns = 0u;
    u64 fire_haze_freeze_start_ns = 0u;

    // Lazily allocated only when HDR10 swapchain + hdr_native are active (0 MiB in SDR).
    VideoCore::HostImage native_hdr_img;
    vk::UniqueImageView native_hdr_view;
    VideoCore::HostImage pre_hud_sdr_img;
    vk::UniqueImageView pre_hud_sdr_view;
    VideoCore::HostImage pre_hud_copy_img;
    vk::UniqueImageView pre_hud_copy_view;
    vk::Format pre_hud_copy_format = vk::Format::eUndefined;
    bool pre_hud_copy_swap_rb = false;
    vk::Extent2D native_hdr_extent{};
    std::mutex native_hdr_mutex;
    std::atomic<bool> pending_native_hdr_fast{false};
    NativeHdrOutput pending_native_hdr{};
    bool logged_native_hdr = false;

    // Cached depth-only (`eDepth`) sampled view of live `Z_main` for Rom's Moonside Lake DoF/MB.
    vk::Image live_depth_view_img = VK_NULL_HANDLE;
    u64 live_depth_view_uid = 0u;
    vk::Format live_depth_view_fmt = vk::Format::eUndefined;
    vk::UniqueImageView live_depth_view;
};

} // namespace Vulkan

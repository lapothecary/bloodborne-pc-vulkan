// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 (v1.3.9-beta): Native Volumetric Froxel Fog (Vulkan 1.2/1.3 Compute, All GPUs).
//
// Zero hardware RT extensions required; strictly Set 0 push descriptors only.
// Default = Off (0.00 ms overhead, 0 B VRAM allocated). All 3D froxel volumes and pipelines
// allocate lazily on first activation and release immediately when switched back to Off.
//
// 4-Pass Pipeline (executes directly after GXLightComposite ps_32e47788 + NativeSsr, before VFX &
// NativePostFx Bloom/Tonemap/3D LUT/Upscaler):
//   0. `volumetric_fog_resolve.comp`   : Single-workgroup `(1,1,1)` dominant scene LightSet resolve
//                                        (rejects sky/alpha-pass slots + temporal zone smoothing)
//   1. `volumetric_fog_inject.comp`    : Unified GPARAM fog + 3D world-space low mist + 3D jittered
//                                        4-cascade CSM Moon/Sun + Clustered local halos + temporal blend
//   2. `volumetric_fog_integrate.comp` : Front-to-back analytic exponential transmittance raymarch
//   3. `volumetric_fog_apply.frag`     : Resolution-independent continuous 3D froxel HDR composite
#pragma once

#include <array>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "render/clustered_light_types.h"
#include "render/volumetric_fog_types.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class Instance;
class PipelineCache;
class Runtime;
class Scheduler;

/// CSM 4-cascade atlas & matrices captured during `ps_f55643de` on the main scene.
struct VolFogCsmCapture {
    vk::ImageView csm_atlas_view{};
    vk::ImageLayout csm_atlas_layout{vk::ImageLayout::eDepthStencilReadOnlyOptimal};
    VideoCore::ImageId csm_atlas_id{};
    u64 csm_atlas_uid{0u};
    vk::ImageView csm_dyn_view{};
    u32 csm_dyn_mask{0u};
    vk::DescriptorBufferInfo ssbo1_info{}; ///< cbPerScene (`sm0..sm3` x 4 + `split0..2`)
    vk::DescriptorBufferInfo ssbo2_info{}; ///< cbSceneParam (`FC_MatrixProj` + `fade`)
    u32 b0_dword_offset{0u};
    u32 b1_dword_offset{0u};
    bool valid{false};
};

/// Directional Moon/Sun light parameters captured during `ps_d92266b9` on the main scene.
struct VolFogDirLightCapture {
    vk::DescriptorBufferInfo ssbo1_info{}; ///< Per-lightset `L0/D0/L1/D1/sh_w`
    u32 d0_dword_offset{0u};
    bool valid{false};
};

/// All per-frame live engine inputs passed to `VkVolumetricFog::Execute`.
struct VolFogFrameInputs {
    // Scene depth & GBuffer0 (`.w` = `lset_idx`) from `ps_32e47788`:
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eDepthStencilReadOnlyOptimal};
    vk::ImageView g0_view{};
    vk::ImageLayout g0_layout{vk::ImageLayout::eShaderReadOnlyOptimal};

    // Live GPARAM FogBank CB (`ps_32e47788` `ssbo_1`):
    vk::DescriptorBufferInfo fog_ssbo1_info{};
    u32 fog_d0_dword_offset{0u};
    bool fog_cb_valid{false};

    // Live CSM & Directional Moon/Sun captures:
    VolFogCsmCapture csm{};
    VolFogDirLightCapture dir{};

    // Live Clustered Local Point/Spot Light buffers (`VkClusteredLightPass`):
    vk::Buffer cluster_lights_buf{};
    vk::Buffer cluster_spot_proj_buf{};
    vk::Buffer cluster_grid_buf{};
    vk::Buffer cluster_indices_buf{};
    u32 cluster_light_count{0u};
    u32 cluster_spot_count{0u};
    bool cluster_z_neg_fwd{false};
    ClusterDepthParams cluster_depth{};
    bool clustered_valid{false};
};

class VkVolumetricFog {
public:
    VkVolumetricFog(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                    PipelineCache* pipeline_cache = nullptr);
    ~VkVolumetricFog();

    VkVolumetricFog(const VkVolumetricFog&) = delete;
    VkVolumetricFog& operator=(const VkVolumetricFog&) = delete;

    /// Executes Pass 0..2 (`Resolve` + `Inject` + `Integrate`), and either runs Pass 3 (`Apply`)
    /// immediately (legacy Yebis2 fallback) or defers Pass 3 (`defer_apply = true`) until after
    /// Bloodborne draws the Skybox, Moon, Water & forward passes right at `NativePostFx::Execute`.
    /// Returns `true` iff Vulkan commands were recorded (caller must invalidate bound graphics state).
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const VolFogFrameInputs& in, int mode,
                               const CameraMotion::SsrCameraSnapshot& cam,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u, bool defer_apply = false);

    /// True when Pass 0..2 completed for this frame and Pass 3 (`Apply`) is waiting for
    /// `NativePostFx::Execute` (post-Skybox, pre-Upscaler/Bloom/Tonemap).
    [[nodiscard]] bool HasPendingApply() const noexcept {
        return pending_apply_ && targets_allocated_ && bool(integrated_view_);
    }

    void ClearPendingApply() noexcept {
        pending_apply_ = false;
    }

    /// Executes the deferred Pass 3 (`volumetric_fog_apply.frag`) HDR composite after Skybox/Water/VFX
    /// and immediately before `TemporalUpscaler::RunPrePostHdr` & PostFX.
    /// - When `proxy_img != VK_NULL_HANDLE`: wraps rendering with `proxy_restore_layout -> ColorAttachment
    ///   -> proxy_restore_layout` barriers so `SceneTargets` layout tracking stays exact.
    /// - When `proxy_img == VK_NULL_HANDLE`: caller transitions full-res `hdr_image` via `Runtime::Transit`.
    [[nodiscard]] bool ApplyDeferred(vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                     vk::Image proxy_img, vk::ImageLayout proxy_restore_layout,
                                     u32 w, u32 h, vk::ImageView depth_view,
                                     vk::ImageLayout depth_layout);

    /// Immediately reclaims all 3D froxel VRAM targets & scratch buffers when turned Off.
    void ReleaseDisabledTargets();

    /// Invalidates temporal history cleanly (e.g. on loading screen / teleport / mode switch).
    void ResetHistory() noexcept {
        has_prev_frame_ = false;
    }

    [[nodiscard]] bool HasAllocatedTargets() const noexcept {
        return targets_allocated_;
    }

    [[nodiscard]] VolumetricFogGridProfile ActiveProfile() const noexcept {
        return profile_;
    }

    /// Standalone Vulkan compute verification helper for `tests/test_volumetric_fog.cpp`:
    /// runs real `Inject` + `Integrate` compute shaders on the Vulkan device and reads back all
    /// `D = 64` RGBA16F slices of center ray `(W/2, H/2, 0..D-1)` unpacked to float4.
    [[nodiscard]] bool RunComputeValidationReadback(const VolFogUbo& ubo,
                                                    std::vector<std::array<float, 4>>& out_column);

private:
    bool EnsureInit();
    bool EnsureTargets();
    void DestroyBuffers();
    void ReleaseTargets(bool finish_scheduler);
    vk::Pipeline GetOrCreateApplyPipeline(vk::Format color_format);

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    PipelineCache* pipeline_cache_{nullptr};

    bool initialized_{false};
    bool init_failed_{false};
    bool targets_allocated_{false};
    bool targets_primed_{false};

    VolumetricFogGridProfile profile_{};

    vk::UniqueSampler linear_clamp_sampler_;
    vk::UniqueSampler point_clamp_sampler_;
    vk::UniqueSampler shadow_cmp_sampler_;

    vk::UniqueDescriptorSetLayout resolve_ds_layout_;
    vk::UniquePipelineLayout resolve_pipe_layout_;
    vk::UniquePipeline resolve_pipeline_;

    vk::UniqueDescriptorSetLayout inject_ds_layout_;
    vk::UniquePipelineLayout inject_pipe_layout_;
    vk::UniquePipeline inject_pipeline_;

    vk::UniqueDescriptorSetLayout integrate_ds_layout_;
    vk::UniquePipelineLayout integrate_pipe_layout_;
    vk::UniquePipeline integrate_pipeline_;

    vk::UniqueDescriptorSetLayout apply_ds_layout_;
    vk::UniquePipelineLayout apply_pipe_layout_;
    vk::UniqueShaderModule apply_vs_;
    vk::UniqueShaderModule apply_fs_;
    std::unordered_map<vk::Format, vk::UniquePipeline> apply_pipelines_;

    // 3D Froxel Volumes (RGBA16F): 2 ping-pong scatter volumes + 1 integrated LUT.
    std::array<VideoCore::HostImage, 2> scatter_vol_{};
    std::array<vk::UniqueImageView, 2> scatter_view_{};
    VideoCore::HostImage integrated_vol_{};
    vk::UniqueImageView integrated_view_{};

    // Tiny 1x1 fallback images so optional inputs (CSM / G0) always bind valid Vulkan views.
    VideoCore::HostImage dummy_2d_img_{};
    vk::UniqueImageView dummy_2d_view_{};
    VideoCore::HostImage dummy_depth_img_{};
    vk::UniqueImageView dummy_depth_view_{};

    // Device-local UBO (256 B), dummy SSBO (256 B), and persistent scene atmosphere state (96 B).
    VkBuffer ubo_buf_{VK_NULL_HANDLE};
    VmaAllocation ubo_alloc_{VK_NULL_HANDLE};
    VkBuffer dummy_ssbo_buf_{VK_NULL_HANDLE};
    VmaAllocation dummy_ssbo_alloc_{VK_NULL_HANDLE};
    VkBuffer scene_state_buf_{VK_NULL_HANDLE};
    VmaAllocation scene_state_alloc_{VK_NULL_HANDLE};

    // Deferred post-Skybox Pass 3 (`Apply`) state.
    bool pending_apply_{false};
    int pending_mode_{0};
    VolFogApplyPushConstants pending_apply_pc_{};

    // Temporal & world-space drift state.
    u32 frame_counter_{0u};
    u32 ping_pong_{0u};
    int last_mode_{0};
    u64 wind_start_ns_{0u};
    u64 wind_freeze_start_ns_{0u};
    CameraMotion::SsrCameraSnapshot prev_cam_{};
    bool has_prev_frame_{false};
};

} // namespace Vulkan

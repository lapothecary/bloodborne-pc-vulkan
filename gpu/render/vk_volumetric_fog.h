// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 1 (v1.3.9-beta): Native Volumetric Froxel Fog (Vulkan 1.2/1.3 Compute, All GPUs).
//
// Zero hardware RT extensions required; strictly Set 0 push descriptors only.
// Default = Off (0.00 ms overhead, 0 B VRAM allocated). All 3D froxel volumes and pipelines
// allocate lazily on first activation and release immediately when switched back to Off.
//
// 3-Pass Pipeline (executes directly after GXLightComposite ps_32e47788 + NativeSsr, before VFX &
// NativePostFx Bloom/Tonemap/3D LUT/Upscaler):
//   1. `volumetric_fog_inject.comp`    : GPARAM fog color/height/distance + 4-cascade CSM shadowed
//                                        Moon/Sun + Clustered Point/Spot lights + 3D temporal blend
//   2. `volumetric_fog_integrate.comp` : Front-to-back analytic exponential transmittance raymarch
//   3. `volumetric_fog_apply.frag`     : Resolution-independent trilinear 3D froxel HDR composite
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

    /// Executes the 3-pass Volumetric Froxel Fog pipeline onto `hdr_image` (or its active reduced
    /// proxy under DLSS/FSR/XeSS) right after `ps_32e47788` + `NativeSsr` and before VFX/PostFX.
    /// Returns `true` iff Vulkan commands were recorded (caller must invalidate bound graphics state).
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const VolFogFrameInputs& in, int mode,
                               const CameraMotion::SsrCameraSnapshot& cam,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u);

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

    // Device-local UBO (256 B) and zeroed dummy SSBO (256 B) for disabled optional buffer slots.
    VkBuffer ubo_buf_{VK_NULL_HANDLE};
    VmaAllocation ubo_alloc_{VK_NULL_HANDLE};
    VkBuffer dummy_ssbo_buf_{VK_NULL_HANDLE};
    VmaAllocation dummy_ssbo_alloc_{VK_NULL_HANDLE};

    // Temporal state.
    u32 frame_counter_{0u};
    u32 ping_pong_{0u};
    int last_mode_{0};
    CameraMotion::SsrCameraSnapshot prev_cam_{};
    bool has_prev_frame_{false};
};

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Compute SSR v2 (AAA FidelityFX SSSR-Style Architecture):
// Runs directly after GXLightComposite (ps_32e47788) on current-frame pre-VFX opaque HDR:
//   1. Single-pass LDS 5-mip Min-Z Hi-Z + 16x16 Glossy Tile Classifier (native_ssr_hiz.comp)
//      - Class 0 (dry/sky): completely skipped (0.00 ms, 0 bytes written)
//      - Class 1 (semi-rough or Standard): Half-Res 2x1 Checkerboard indirect list
//      - Class 2 (Ultra glossy/mirror >= 0.62): Full-Res 2x1 Checkerboard indirect list
//   2. Single-pass LDS 5-mip soft-firefly-clamped pre-VFX radiance pyramid (native_ssr_radiance_spd.comp)
//   3. Indirect Hi-Z Cell-Boundary DDA + Heitz 2018 GGX VNDF Raymarcher (native_ssr_trace.comp)
//   4. Indirect Active-Tile Spatiotemporal Resolve + Parallax-Correct Virtual Reflection
//      Reprojection + Salvi Variance Clipping (native_ssr_resolve.comp)
//   5. Tile-masked Energy-Conserving PBR Composite (native_ssr_composite.frag)
#pragma once

#include <array>
#include <unordered_map>

#include "common/types.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class Instance;
class Runtime;
class Scheduler;

struct NativeSsrInputs {
    vk::ImageView gloss_view{};
    vk::ImageLayout gloss_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout = vk::ImageLayout::eDepthStencilReadOnlyOptimal;
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageView spec_view{};
    vk::ImageLayout spec_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageView ao_view{};
    vk::ImageLayout ao_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageView env_view{};
    vk::ImageLayout env_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    std::array<VideoCore::ImageId, 6> img_ids{};
    std::array<u64, 6> img_uids{};
    vk::DescriptorBufferInfo ssbo1_info{}; ///< cbLightAccParam (invProj + invView) from ps_3fe9e964
    vk::DescriptorBufferInfo ssbo2_info{}; ///< ao_w constants from ps_3fe9e964
    u32 d0_dword_offset = 0u;
    u32 d1_dword_offset = 0u;
    bool valid = false;
};

class NativeSsr {
public:
    NativeSsr(const Instance& instance, Scheduler& scheduler, Runtime& runtime);
    ~NativeSsr();

    NativeSsr(const NativeSsr&) = delete;
    NativeSsr& operator=(const NativeSsr&) = delete;

    /// Executes native Vulkan 1.3 Compute SSR v2 onto `hdr_image` (or its active reduced proxy)
    /// right after `ps_32e47788_atmos_fog` (BEFORE any GXFfx blood/fire particles are drawn).
    /// `mode`: 1 = Standard (half-res 2x1 checkerboard + temporal resolve + bilateral upsample),
    ///         2 = Ultra (gloss-adaptive full/half 2x1 checkerboard + full-res temporal resolve).
    void Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view, const NativeSsrInputs& in,
                 int mode, bool spec_ao_on, const CameraMotion::SsrCameraSnapshot& cam,
                 vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u, u32 proxy_h = 0u);

    /// Reclaims intermediate VRAM targets immediately when SSR is turned Off in settings.
    void ReleaseDisabledTargets();

private:
    static constexpr u32 kPyramidMips = 5u;

    bool EnsureInit();
    bool EnsureTargets(u32 full_w, u32 full_h, bool ultra_mode);
    void DestroyBuffers();
    vk::Pipeline GetOrCreateCompositePipeline(vk::Format color_format);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;

    bool initialized = false;
    bool init_failed = false;

    vk::UniqueSampler trilinear_sampler;

    vk::UniqueDescriptorSetLayout hiz_ds_layout;
    vk::UniquePipelineLayout hiz_layout;
    vk::UniquePipeline hiz_pipeline;

    vk::UniqueDescriptorSetLayout rad_ds_layout;
    vk::UniquePipelineLayout rad_layout;
    vk::UniquePipeline rad_pipeline;

    vk::UniqueDescriptorSetLayout trace_ds_layout;
    vk::UniquePipelineLayout trace_layout;
    vk::UniquePipeline trace_full_pipeline;
    vk::UniquePipeline trace_half_pipeline;

    vk::UniqueDescriptorSetLayout resolve_ds_layout;
    vk::UniquePipelineLayout resolve_layout;
    vk::UniquePipeline resolve_full_pipeline;
    vk::UniquePipeline resolve_half_pipeline;

    vk::UniqueDescriptorSetLayout comp_ds_layout;
    vk::UniquePipelineLayout comp_layout;
    vk::UniqueShaderModule comp_vs;
    vk::UniqueShaderModule comp_fs;
    std::unordered_map<vk::Format, vk::UniquePipeline> comp_pipelines;

    VideoCore::HostImage hiz_pyramid;
    vk::UniqueImageView hiz_full_view;
    std::array<vk::UniqueImageView, kPyramidMips> hiz_mip_views;
    std::array<vk::Extent2D, kPyramidMips> hiz_mip_extents{};

    VideoCore::HostImage rad_pyramid;
    vk::UniqueImageView rad_full_view;
    std::array<vk::UniqueImageView, kPyramidMips> rad_mip_views;
    std::array<vk::Extent2D, kPyramidMips> rad_mip_extents{};

    // Raw single-frame checkerboard trace outputs (active tiles only; never cleared).
    VideoCore::HostImage raw_trace_img;
    vk::UniqueImageView raw_trace_view;
    VideoCore::HostImage raw_hit_img;
    vk::UniqueImageView raw_hit_view;

    // Ping-pong resolved history (RGBA16F), depth+gloss metadata (RG16F), and tile mask (R8UI).
    std::array<VideoCore::HostImage, 2> history_img;
    std::array<vk::UniqueImageView, 2> history_view;
    std::array<VideoCore::HostImage, 2> meta_img;
    std::array<vk::UniqueImageView, 2> meta_view;
    std::array<VideoCore::HostImage, 2> tile_mask_img;
    std::array<vk::UniqueImageView, 2> tile_mask_view;

    // Device-local indirect dispatch counters (48 B), compact tile lists, and resolve UBO (128 B).
    VkBuffer indirect_buf = VK_NULL_HANDLE;
    VmaAllocation indirect_alloc = VK_NULL_HANDLE;
    VkBuffer tile_list_buf = VK_NULL_HANDLE;
    VmaAllocation tile_list_alloc = VK_NULL_HANDLE;
    VkBuffer resolve_ubo_buf = VK_NULL_HANDLE;
    VmaAllocation resolve_ubo_alloc = VK_NULL_HANDLE;
    u32 max_tile_count = 0u;

    vk::Extent2D trace_extent{};
    vk::Extent2D tile_extent{};
    u32 allocated_full_w = 0u;
    u32 allocated_full_h = 0u;
    u32 allocated_mips = 0u;
    bool allocated_ultra = false;
    bool targets_primed = false;

    // Temporal history state (ping-pong index + previous camera snapshot).
    u32 frame_counter = 0u;
    u32 ping_pong = 0u;
    CameraMotion::SsrCameraSnapshot prev_cam{};
    bool has_prev_frame = false;
};

} // namespace Vulkan

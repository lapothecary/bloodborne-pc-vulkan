// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Compute Hi-Z Screen-Space Reflections (replaces Kyo's PS4 binary SSR hack).
// Runs directly after GXLightComposite (ps_32e47788) on current-frame pre-VFX opaque HDR:
//   1. Single-pass LDS 5-mip Min-Z Hi-Z depth pyramid (native_ssr_hiz.comp)
//   2. Single-pass LDS 5-mip soft-firefly-clamped pre-VFX radiance pyramid (native_ssr_radiance_spd.comp)
//   3. Hierarchical Min-Z Hi-Z raymarch + linear-meter thickness + binary search (native_ssr_trace.comp)
//   4. Depth+normal bilateral filter & energy-conserving PBR composite (native_ssr_composite.frag)
#pragma once

#include <array>
#include <unordered_map>

#include "common/types.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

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
    vk::DescriptorBufferInfo ssbo1_info{}; ///< cbSceneParam (invProj + invView) from ps_3fe9e964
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

    /// Executes native Vulkan 1.3 Compute Hi-Z SSR onto `hdr_image` (or its active reduced proxy)
    /// right after `ps_32e47788_atmos_fog` (BEFORE any GXFfx blood/fire particles are drawn).
    /// `mode`: 1 = Standard (half-res Hi-Z + joint-bilateral upsample), 2 = Ultra (full-res Hi-Z).
    void Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view, const NativeSsrInputs& in,
                 int mode, bool spec_ao_on, vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                 u32 proxy_h = 0u);

    /// Reclaims intermediate VRAM targets immediately when SSR is turned Off in settings.
    void ReleaseDisabledTargets();

private:
    static constexpr u32 kPyramidMips = 5u;

    bool EnsureInit();
    bool EnsureTargets(u32 full_w, u32 full_h, bool ultra_mode);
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
    vk::UniquePipeline trace_pipeline;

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

    VideoCore::HostImage trace_img;
    vk::UniqueImageView trace_view;
    vk::Extent2D trace_extent{};
    u32 allocated_full_w = 0u;
    u32 allocated_full_h = 0u;
    u32 allocated_mips = 0u;
    bool allocated_ultra = false;
};

} // namespace Vulkan

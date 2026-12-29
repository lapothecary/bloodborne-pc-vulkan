// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the pass between the game's display buffer and the presented frame: a
// full-screen draw into the frame image, encoding for the display (sRGB curve with the user's
// gamma, or HDR passed through).
#pragma once

#include "common/types.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class EncodePass {
public:
    /// Push constants of present_encode.frag.
    struct Settings {
        float gamma = 1.0f;
        /// 0 = SDR sRGB, 1 = passthrough PQ, 2 = ITMO HDR10,
        /// 3 = True Pre-Tonemap FP16 Native HDR10 (with pixel-exact Scaleform HUD isolation),
        /// 4 = Paper-White SDR-in-HDR10 (menus/loading screens without 3D NativePostFX).
        u32 hdr = 0;
        u32 srgb_input = 0;
        /// RCAS strength (0: none) on the finished frame: sharpening without an upscaler.
        float sharpen = 0.0f;
        float hdr_peak_nits = 1000.0f;
        float hdr_paper_white = 200.0f;
        /// Highlight boost into [paper_white..peak_nits] headroom (0.0 = reference, 1.0 = High, 1.5 = Max).
        float hdr_highlight_boost = 1.0f;
        /// Bit 0: Compare Split (left SDR paper-white | right HDR10),
        /// Bit 1: HDR Nit Heatmap debug overlay (BB_HDR_DEBUG=1),
        /// Bit 2: pre_hud_sdr_tex contains post-tonemap AA/RCAS without native FP16 HDR AA.
        u32 hdr_flags = 0u;
        /// Independent HUD / menu UI luminance (nits, 80..500) in HDR10 mode.
        float hdr_ui_nits = 200.0f;
    };

    EncodePass(vk::Device device, vk::Format sdr_output_format);
    ~EncodePass();

    /// Draws `input` (`input_layout`) over all of `output` (color attachment layout, left in it).
    /// When `lut1d_view` is non-null (Pack #2 Pass Fusion of ps_38d65b32), samples Bloodborne's
    /// 1DArray brightness/gamma LUT directly inside EncodePass instead of running a separate pass.
    /// When `native_hdr_view` & `pre_hud_view` are non-null with `settings.hdr == 3`, composites
    /// NativePostFX's unclipped FP16 HDR scene with paper-white Scaleform HUD into BT.2390 PQ.
    void Render(vk::CommandBuffer cmdbuf, vk::ImageView input, vk::ImageView output,
                vk::Extent2D output_size, const Settings& settings,
                vk::ImageLayout input_layout = vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::ImageView lut1d_view = VK_NULL_HANDLE,
                vk::ImageLayout lut1d_layout = vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::ImageView native_hdr_view = VK_NULL_HANDLE,
                vk::ImageView pre_hud_view = VK_NULL_HANDLE);

private:
    vk::UniqueSampler sampler;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline pipeline_sdr;
    vk::UniquePipeline pipeline_hdr;
    vk::UniqueDescriptorSetLayout set_layout_fused;
    vk::UniquePipelineLayout layout_fused;
    vk::UniquePipeline pipeline_sdr_fused;
    vk::UniquePipeline pipeline_hdr_fused;
    vk::UniqueDescriptorSetLayout set_layout_hdr_native;
    vk::UniquePipelineLayout layout_hdr_native;
    vk::UniquePipeline pipeline_hdr_native;
    vk::UniqueDescriptorSetLayout set_layout_fused_hdr_native;
    vk::UniquePipelineLayout layout_fused_hdr_native;
    vk::UniquePipeline pipeline_hdr_native_fused;
};

} // namespace Vulkan

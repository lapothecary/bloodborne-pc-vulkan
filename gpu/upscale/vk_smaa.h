// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: SMAA 1x Ultra & SMAA T2x (third_party/smaa, MIT) for anti_aliasing=smaa / smaa_t2x
// without an upscaler: run on the game's finished LDR scene (RGBA8, gamma space) before the UI
// draws over it. The game's own AA is off then (BbSettings::SyncAntiAliasing).

#pragma once

#include <array>

#include "common/types.h"
#include "vulkan/vk_common.h"
#include "textures/image.h"

namespace Vulkan {

class Instance;
class Scheduler;

class Smaa {
public:
    Smaa(const Instance& instance, Scheduler& scheduler);
    ~Smaa();

    /// Prepares the RG16F motion vector image for `width` x `height` in GENERAL layout so
    /// CameraMotion::RecordMotion can write into MotionView() before Record(..., true).
    bool PrepareMotion(u32 width, u32 height);

    [[nodiscard]] vk::ImageView MotionView() const {
        return *motion_view;
    }

    /// Records the three SMAA 1x Ultra passes (plus the SMAA T2x temporal resolve pass when
    /// `temporal` is true) over `color` (sampled in `color_layout` through `color_view`, a UNORM
    /// view) of `width` x `height`. `subsample_phase` is 1 or 2 when 2-phase SMAA T2x RGSS
    /// subpixel jitter is active, or 0 when unjittered. The result is Output(), RGBA8 in the
    /// GENERAL layout, readable by any later command. False: nothing recorded.
    bool Record(vk::ImageView color_view, vk::ImageLayout color_layout, u32 width, u32 height,
                bool temporal = false, bool reset_history = false, u32 subsample_phase = 0);

    /// Records native Vulkan FXAA 3.11 High Quality (single compute pass) over `color` (sampled
    /// in `color_layout` through `color_view`, a UNORM view) of `width` x `height`. The result is
    /// Output(), RGBA8 in the GENERAL layout. False: nothing recorded.
    bool RecordFxaa(vk::ImageView color_view, vk::ImageLayout color_layout, u32 width, u32 height);

    /// Records native FP16 HDR FXAA 3.11 Quality directly on NativePostFX's unclipped linear
    /// R16G16B16A16_SFLOAT scene (perceptual Reinhard+sqrt luma edge detection, unclipped FP16
    /// bilinear blending). Leaves HdrOutputView() in SHADER_READ_ONLY_OPTIMAL.
    bool RecordFxaaHdr(vk::ImageView hdr_view, vk::ImageLayout hdr_layout, u32 width, u32 height);

    /// Records native FP16 HDR SMAA 1x Ultra (and SMAA T2x temporal resolve when `temporal` is
    /// true and `motion_v` matches) directly on NativePostFX's linear R16G16B16A16_SFLOAT scene.
    /// Leaves HdrOutputView() in SHADER_READ_ONLY_OPTIMAL.
    bool RecordHdr(vk::ImageView hdr_view, vk::ImageLayout hdr_layout, u32 width, u32 height,
                   bool temporal = false, bool reset_history = false, u32 subsample_phase = 0,
                   vk::ImageView motion_v = {});

    [[nodiscard]] vk::Image Output() const {
        return last_output;
    }
    [[nodiscard]] vk::ImageView OutputView() const {
        return last_output_view;
    }
    [[nodiscard]] vk::ImageView HdrOutputView() const {
        return last_hdr_output_view;
    }

private:
    bool EnsureImages(u32 width, u32 height, bool temporal, bool fxaa_only = false);
    bool EnsureHdrImages(u32 width, u32 height, bool temporal, bool fxaa_only = false);
    void UploadLookupTextures();

    const Instance& instance;
    Scheduler& scheduler;
    vk::UniqueSampler linear_sampler;
    vk::UniqueSampler point_sampler;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline edges_pipeline;
    vk::UniquePipeline edges_hdr_pipeline;
    vk::UniquePipeline weights_pipeline;
    vk::UniquePipeline blend_pipeline;
    vk::UniquePipeline blend_hdr_pipeline;
    vk::UniquePipeline resolve_pipeline;
    vk::UniquePipeline resolve_hdr_pipeline;
    vk::UniquePipeline fxaa_pipeline;
    vk::UniquePipeline fxaa_hdr_pipeline;
    VideoCore::HostImage area_image, search_image; ///< SMAA's precomputed lookup textures
    vk::UniqueImageView area_view, search_view;
    bool uploaded = false;
    VideoCore::HostImage edges_image, weights_image, output_image;
    vk::UniqueImageView edges_view, weights_view, output_view;
    VideoCore::HostImage motion_image;
    vk::UniqueImageView motion_view;
    std::array<VideoCore::HostImage, 2> history_images{};
    std::array<vk::UniqueImageView, 2> history_views{};
    u32 history_next = 0;
    bool history_valid = false;
    int last_reported_mode = -1;
    vk::Image last_output{};
    vk::ImageView last_output_view{};
    u32 image_width = 0, image_height = 0;

    // Lazily allocated strictly when HDR10 NativePostFX + FXAA/SMAA are active (0 B in SDR).
    VideoCore::HostImage hdr_edges_image, hdr_weights_image, hdr_output_image;
    vk::UniqueImageView hdr_edges_view, hdr_weights_view, hdr_output_view;
    std::array<VideoCore::HostImage, 2> hdr_history_images{};
    std::array<vk::UniqueImageView, 2> hdr_history_views{};
    u32 hdr_history_next = 0;
    bool hdr_history_valid = false;
    vk::ImageView last_hdr_output_view{};
    u32 hdr_image_width = 0, hdr_image_height = 0;
};

} // namespace Vulkan

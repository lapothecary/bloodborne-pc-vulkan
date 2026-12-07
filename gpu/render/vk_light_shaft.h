// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"
#include "textures/image.h"
#include "textures/texture_cache.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

/// Pack #6: Native Vulkan Half-Res FP16 Compute + Sparse Bilinear Additive Composite for
/// Bloodborne's full-res Light-Shaft pass (`vs 0x637500e0 + ps 0xe55e45eb`,
/// `GXFfxLightShaftTexture.ppo`).
///
/// Pass 2 of Bloodborne's god-rays evaluates an N-tap radial blur of an already-half-res
/// `1280x720` mask texture at full `2560x1440` (4x redundant oversampling + full-screen 59 MB
/// FP16 additive RMW even where god-rays are black). Evaluating the exact N-tap FP16 radial
/// integral at native source resolution (`src_w x src_h`) and compositing via a sparse
/// `discard`-culled bilinear additive triangle cuts Pass 2 GPU cost by ~4x while preserving
/// full unclipped FP16 HDR radiance. Controlled by `BB_LIGHTSHAFT_HLE` (default `1`).
class LightShaftCompute {
public:
    struct RadialPush {
        s32 num_samples = 0;
        u32 ign_enable = 0u;
        f32 decay = 0.0f;
        f32 weight = 0.0f;
        f32 density = 0.0f;
        f32 exposure = 0.0f;
        f32 light_x = 0.0f;
        f32 light_y = 0.0f;
    };
    static_assert(sizeof(RadialPush) == 32u);

    LightShaftCompute(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                      VideoCore::TextureCache& texture_cache);
    ~LightShaftCompute();

    LightShaftCompute(const LightShaftCompute&) = delete;
    LightShaftCompute& operator=(const LightShaftCompute&) = delete;

    static bool Enabled() noexcept;

    bool TryDispatch(VideoCore::ImageId src_id, u32 src_mip, u32 src_layer,
                     VideoCore::ImageId dst_id, u32 dst_mip, u32 dst_layer,
                     const u8* cb_ptr, u32 cb_size_bytes, bool ign_enable);

private:
    void EnsurePipelines();
    void EnsureHalfTarget(u32 w, u32 h);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::TextureCache& texture_cache;

    vk::UniqueSampler linear_clamp_sampler;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout radial_pipe_layout;
    vk::UniquePipeline radial_pipeline;
    vk::UniquePipelineLayout comp_pipe_layout;
    vk::UniquePipeline comp_pipeline;

    VideoCore::HostImage half_img;
    vk::UniqueImageView half_view;
    u32 half_w = 0u;
    u32 half_h = 0u;

    bool logged_active = false;
};

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Full-Resolution Compute Ambient Occlusion.
// Replaces Bloodborne's half-res SSAO2 generation + bilateral upscale with full-resolution
// compute algorithms writing directly into Bloodborne's full-res R8Unorm [r13+0xc0] target:
//   - Algorithm::Vbao   (1): 32-bit Cosine-Weighted Visibility Bitmask AO (finite thickness +
//                            algebraic zero-acos bitmask + Jimenez 2016 Multi-Bounce AO)
//   - Algorithm::XeGtao (2): Full-Res Intel XeGTAO (horizon integral + thin-occluder guard +
//                            Jimenez 2016 Multi-Bounce AO)
#pragma once

#include <array>

#include "common/types.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class PipelineCache;
class Runtime;
class Scheduler;

struct NativeAoSceneParams {
    std::array<float, 4> p0{};       // invProj row 0
    std::array<float, 4> p1{};       // invProj row 1
    std::array<float, 4> p2{};       // invProj row 2
    std::array<float, 4> p3{};       // invProj row 3
    std::array<float, 3> m0{};       // world->view normal row 0
    std::array<float, 3> m1{};       // world->view normal row 1
    std::array<float, 3> m2{};       // world->view normal row 2
    float ao_scale = 1.0f;           // ssbo_1[b0 + 36]
    float ao_bias = 0.0f;            // ssbo_1[b0 + 37]
    float r_scale_half = 40.0f;      // ssbo_1[b0 + 40] (half-res scale from GPARAM)
    float r_min_half = 4.0f;         // ssbo_1[b0 + 41]
    float r_max_half = 48.0f;        // ssbo_1[b0 + 42]
    VideoCore::ImageId normal_id{};  // G-Buffer world-space normal target from ps_cbbca5dc/83da8467
    u64 normal_uid = 0u;
    vk::ImageView normal_view{};
    bool valid = false;
};

class NativeAo {
public:
    enum class Algorithm : int {
        Disabled = 0, // Off or Default (original PS4 SSAO)
        Vbao = 1,
        XeGtao = 2,
    };

    NativeAo(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
             VideoCore::TextureCache& texture_cache, PipelineCache* pipeline_cache = nullptr);
    ~NativeAo();

    NativeAo(const NativeAo&) = delete;
    NativeAo& operator=(const NativeAo&) = delete;

    /// Startup compute PSO prewarm (invoked on `bb:PsoPrewarm` before gameplay; 0 VRAM targets).
    void PrewarmPipelines();

    /// Captures exact per-frame camera/normal/GPARAM SSAO parameters from `ps_cbbca5dc` or
    /// `ps_83da8467`. Returns true if the caller can safely skip the half-res fragment pass.
    bool CaptureSceneParams(const u8* ssbo1_ptr, u32 ssbo1_size_bytes,
                            VideoCore::ImageId normal_id, u64 normal_uid,
                            vk::ImageView normal_view);

    /// Executes the selected Full-Res Native Vulkan 1.3 Compute AO pipeline and writes the final
    /// full-res R8Unorm AO directly into `dst_id` ([r13+0xc0]), replacing `ps_c45c51cb`.
    bool TryDispatch(Algorithm algo, VideoCore::ImageId depth_id, vk::ImageView depth_view,
                     VideoCore::ImageId dst_id, u32 dst_mip, u32 dst_layer,
                     VideoCore::ImageId fallback_normal_id, u64 fallback_normal_uid,
                     vk::ImageView fallback_normal_view);

    /// Frees intermediate VRAM targets immediately when switching back to Off / Default.
    void ReleaseDisabledTargets();

    [[nodiscard]] bool HasCapturedSceneParams() const noexcept {
        return scene_params.valid;
    }

    /// Pure policy deciding whether NativeAo should target the reduced-resolution SceneTargets
    /// proxy (independent of whether depth was transiently resolved to native earlier in the
    /// frame — `native_ao_prefilter.comp` handles `src_sz != mip0_size` cleanly with zero shift).
    [[nodiscard]] static constexpr bool ShouldUseProxyTarget(bool scene_reduced, bool dst_eligible,
                                                             u32 dst_layer, bool dst_has_storage,
                                                             u32 proxy_w, u32 proxy_h) noexcept {
        return scene_reduced && dst_eligible && dst_layer == 0u && dst_has_storage &&
               proxy_w >= 32u && proxy_h >= 32u;
    }

private:
    static constexpr u32 kPyramidMips = 5u;

    bool EnsureInit();
    bool EnsureTargets(u32 full_w, u32 full_h);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::TextureCache& texture_cache;
    PipelineCache* pipeline_cache{nullptr};

    bool initialized = false;
    bool init_failed = false;

    vk::UniqueSampler point_clamp_sampler;

    vk::UniqueDescriptorSetLayout prefilter_ds_layout;
    vk::UniquePipelineLayout prefilter_layout;
    vk::UniquePipeline prefilter_pipeline;

    vk::UniqueDescriptorSetLayout main_ds_layout;
    vk::UniquePipelineLayout main_layout;
    vk::UniquePipeline main_vbao_pipeline;
    vk::UniquePipeline main_xegtao_pipeline;

    vk::UniqueDescriptorSetLayout denoise_ds_layout;
    vk::UniquePipelineLayout denoise_layout;
    vk::UniquePipeline denoise_pass1_pipeline; // R16F -> R16F (5x5 stride-1 LDS)
    vk::UniquePipeline denoise_pass2_pipeline; // R16F -> R8Unorm (3x3 stride-2 LDS)

    VideoCore::HostImage depth_pyramid;
    vk::UniqueImageView depth_pyramid_full_view;
    std::array<vk::UniqueImageView, kPyramidMips> depth_mip_views;
    std::array<vk::Extent2D, kPyramidMips> depth_mip_extents{};

    VideoCore::HostImage ao_raw_img;
    vk::UniqueImageView ao_raw_view;

    VideoCore::HostImage ao_ping_img;
    vk::UniqueImageView ao_ping_view;

    u32 allocated_w = 0u;
    u32 allocated_h = 0u;
    u32 allocated_mips = 0u;
    int last_logged_algo = -1;
    u32 last_logged_w = 0u;
    u32 last_logged_h = 0u;

    NativeAoSceneParams scene_params{};
};

} // namespace Vulkan

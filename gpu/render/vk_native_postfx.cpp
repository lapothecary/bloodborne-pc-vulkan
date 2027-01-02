// SPDX-License-Identifier: GPL-2.0-or-later
// Remaster v2: Native Vulkan 1.3 Post-Process pipeline — Step 1:
// Unified Tonemap + Original 16x16x16 3D LUT + True Black & Vibrance +
// Resolution-Independent Chromatic Aberration + Optical Vignette + True-dt Auto-Exposure.

#include "render/vk_native_postfx.h"
#include "render/bb_draw_bisect.h"
#include "render/yebis_bloom_math.h"
#include "shim/bbport_cheats.h"
#include "shim/bbport_guest_hooks.h"
#include "shim/bbport_threads.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/native_postfx_auto_exp_comp.h"
#include "bbgpu/shaders/native_postfx_bloom_down_comp.h"
#include "bbgpu/shaders/native_postfx_bloom_up_comp.h"
#include "bbgpu/shaders/native_postfx_dof_bokeh_comp.h"
#include "bbgpu/shaders/native_postfx_dof_coc_comp.h"
#include "bbgpu/shaders/native_postfx_dof_comp_comp.h"
#include "bbgpu/shaders/native_postfx_fire_haze_copy_frag.h"
#include "bbgpu/shaders/native_postfx_fire_haze_copy_vert.h"
#include "bbgpu/shaders/native_postfx_fire_haze_frag.h"
#include "bbgpu/shaders/native_postfx_fire_haze_vert.h"
#include "bbgpu/shaders/native_postfx_luma_hist_comp.h"
#include "bbgpu/shaders/native_postfx_mb_blur_comp.h"
#include "bbgpu/shaders/native_postfx_mb_vel_comp.h"
#include "bbgpu/shaders/native_postfx_ssgi_prefilter_comp.h"
#include "bbgpu/shaders/native_postfx_ssgi_trace_comp.h"
#include "bbgpu/shaders/native_postfx_ssgi_upsample_frag.h"
#include "bbgpu/shaders/native_postfx_tonemap_frag.h"
#include "bbgpu/shaders/native_postfx_tonemap_fused_frag.h"
#include "bbgpu/shaders/native_postfx_tonemap_fused_hdr_frag.h"
#include "bbgpu/shaders/native_postfx_tonemap_hdr_frag.h"
#include "buffers/buffer_cache.h"
#include "gcn/regs_targets.h"
#include "gcn/sharps.h"
#include "render/runtime.h"
#include "upscale/vk_scene_resolution.h"
#include "render/scheduler.h"
#include "render/vk_async_compute.h"
#include "render/vk_fire_heat_haze.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "render/vk_rt_hash_grid.h"
#include "render/vk_rt_path_tracer.h"
#include "render/vk_rt_restir_di.h"
#include "render/vk_rt_gi.h"
#include "render/vk_rt_reflections.h"
#include "render/vk_rt_shadows.h"
#include "render/vk_volumetric_fog.h"
#include "shader/info.h"
#include "shim/bbport_frame_rate.h"
#include "shim/bbport_settings.h"
#include "shim/bbport_toggles.h"
#include "textures/direct_textures.h"
#include "textures/texture_cache.h"
#include "upscale/vk_camera_motion.h"
#include "upscale/vk_temporal_upscaler.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

struct HistPush {
    u32 width;
    u32 height;
    float min_log_lum;
    float inv_log_lum_range;
    float meter_min_x;
    float meter_min_y;
    float meter_max_x;
    float meter_max_y;
    float scene_lum_scale;
    u32 stride;
};
static_assert(sizeof(HistPush) == 40);

struct AutoExpPush {
    float min_log_lum;
    float log_lum_range;
    float middle_gray;
    float min_exposure;
    float max_exposure;
    float manual_exposure;
    float dt_sec;
    float bright_adapt_rate;
    float dark_adapt_rate;
    float bright_speed_limit;
    float dark_speed_limit;
    u32 flags;
};
static_assert(sizeof(AutoExpPush) == 48);

struct BloomDownPush {
    u32 dst_w;
    u32 dst_h;
    float inv_src_w;
    float inv_src_h;
    float manual_exposure;
    float inv_scene_lum_scale;
    float threshold;
    float knee;
    float luma_gamma;
    float remap_factor;
    u32 flags;
    float min_log_lum;
    float inv_log_lum_range;
    float meter_min_x;
    float meter_min_y;
    float meter_max_x;
    float meter_max_y;
};
static_assert(sizeof(BloomDownPush) == 68);

struct BloomUpPush {
    u32 dst_w;
    u32 dst_h;
    float radius_x;
    float radius_y;
    float up_weight;
    float cur_weight;
    float lds_w0;
    float lds_w1;
    float lds_w2;
};
static_assert(sizeof(BloomUpPush) == 36);

struct MbVelUbo {
    float clip_to_prev[16];
    float params0[4];  // x=cam_scale, y=obj_scale, z=cam_max_uv, w=obj_max_uv
    float params1[4];  // x=fps_q4, y=inv_enc_scale, z=self_deadzone_ndc, w=0
    u32 dims_flags[4]; // x=dst_w, y=dst_h, z=flags, w=reserved
};
static_assert(sizeof(MbVelUbo) == 112);

struct MbBlurPush {
    u32 width;
    u32 height;
    float inv_vel_w;
    float inv_vel_h;
    u32 frame_index;
    u32 flags;
};
static_assert(sizeof(MbBlurPush) == 24);

struct DofUbo {
    float clip_phys[4];    // x=nearZ, y=farZ, z=focusDist, w=physCocFactor
    float near_params[4];  // x=nearStart, y=nearEnd, z=nearCocUv, w=negCocScale
    float far_params[4];   // x=farStart,  y=farEnd,  z=farCocUv,  w=posCocScale
    float misc_params[4];  // x=farCutoff, y=maxCocUv, z=aspect, w=dofScale
    u32 dims_flags[4];     // x=half_w, y=half_h, z=full_w, w=full_h
    u32 mode_flags[4];     // x=flags (bit0=custom, bit1=nearCust, bit2=farCust), y=frame_index, z=0, w=0
    float depth_jitter[4]; // xy=render-pixel jitter of depth_tex, zw=0
};
static_assert(sizeof(DofUbo) == 112);

struct DofBokehPush {
    u32 width;
    u32 height;
    float inv_aspect;
    float max_coc_uv;
    u32 frame_index;
    u32 reserved;
};
static_assert(sizeof(DofBokehPush) == 24);

struct SsgiPrefilterPush {
    u32 mip0_w;
    u32 mip0_h;
    u32 mip1_w;
    u32 mip1_h;
    u32 mip2_w;
    u32 mip2_h;
    u32 mip3_w;
    u32 mip3_h;
    float inv_mip0_w;
    float inv_mip0_h;
    u32 mode;
    u32 flags;
};
static_assert(sizeof(SsgiPrefilterPush) == 48);

struct SsgiTracePush {
    u32 dst_w;
    u32 dst_h;
    u32 d1_offset;
    float aspect;
    u32 flags;
};
static_assert(sizeof(SsgiTracePush) == 20);

struct SsgiUpsamplePush {
    float inv_half_w;
    float inv_half_h;
    u32 flags;
    float intensity;
};
static_assert(sizeof(SsgiUpsamplePush) == 16);

struct TonemapUbo {
    float tone_params[4];  // x=exposure, y=inv_gamma, z=tone_factor, w=filmic_contrast
    float scene_vig[4];    // x=inv_scene_lum_scale, y=vig_power, z=vig_tan_half_fov, w=aspect
    float color_corr[4];   // x=hue_rad, y=saturation, z=value_scale, w=contrast
    float ca_params[4];    // xy=lat_disp, zw=uni_disp
    float bloom_params[4]; // x=bloom_ps4_intensity, y=inv_out_w, z=reserved1, w=inv_out_h
    u32 flags_misc[4];     // x=flags, y=tone_type, z=ca_samples, w=frame_index
    float hdr_params[4];   // x=x_anchor, y=slope_anchor, z=color_preserve, w=y_anchor
    float bloom_extra[4];  // x=inv_luma_gamma (1/BloomLuminanceGamma), y=bloom_user_scale, z=ca_intensity, w=ca_falloff
};
static_assert(sizeof(TonemapUbo) == 128);

constexpr u32 kShaderFlagLut3d = 1u << 0;
constexpr u32 kShaderFlagAutoExp = 1u << 1;
constexpr u32 kShaderFlagCa = 1u << 2;
constexpr u32 kShaderFlagTrueBlack = 1u << 3;
constexpr u32 kShaderFlagBgraExport = 1u << 4;
constexpr u32 kShaderFlagBloom = 1u << 5;
constexpr u32 kShaderFlagMbFused = 1u << 6;
constexpr u32 kShaderFlagDofFused = 1u << 7;
constexpr u32 kShaderFlagCaClassic = 1u << 9;

struct FusedPostPush {
    u32 width;
    u32 height;
    float inv_vel_w;
    float inv_vel_h;
};
static_assert(sizeof(FusedPostPush) == 16);

constexpr float kMinLogLum = -10.0f;
constexpr float kMaxLogLum = 6.0f;
constexpr float kLogLumRange = kMaxLogLum - kMinLogLum;

constexpr VkDeviceSize kHistBufBytes = 256u * sizeof(u32);
constexpr VkDeviceSize kExpStateBufBytes = 64u;

// Exact 14-entry Yebis2 GlareShape preset Bloom scale table (fGlareLuminance * fBloomLuminance)
// extracted from eboot.bin 0xc6df70..0xc6e700 (applied at 0xc01340..0xc0134e for shapes 0..13;
// shape 14 = Custom is applied upstream via GPARAM customGlareLum * customBloomLum).
constexpr std::array<float, 14> kYebisGlareShapeBloomScale = {
    0.00f, // 0: Disable
    1.00f, // 1: Bloom (1.00 * 1.00)
    1.00f, // 2: Lens Flare (1.00 * 1.00)
    1.00f, // 3: Standard (1.00 * 1.00)
    1.44f, // 4: Cheap Lens Camera (1.20 * 1.20)
    1.00f, // 5: Afterimage (1.00 * 1.00)
    1.50f, // 6: Cross Screen Filter (1.00 * 1.50)
    1.50f, // 7: Spectral Cross Filter (1.00 * 1.50)
    1.50f, // 8: Snow Cross Filter (1.00 * 1.50)
    1.50f, // 9: Spectral Snow Cross (1.00 * 1.50)
    1.50f, // 10: Sunny Cross Filter (1.00 * 1.50)
    1.50f, // 11: Spectral Sunny Cross (1.00 * 1.50)
    1.50f, // 12: Horizontal Streak (1.00 * 1.50)
    1.50f, // 13: Vertical Streak (1.00 * 1.50)
};

// Exact 21-entry Yebis2 Sensitometric S-Curve contrast lookup table extracted from eboot.bin
// (file offset 0x2be3fa0, sampled at 0xc31e07..0xc31e94 for c832 / c833 in ps_5e67d866.frag).
constexpr std::array<float, 21> kYebisSensitometricTable = {
    0.000000f, 0.048482f, 0.090533f, 0.127458f, 0.160230f, 0.189600f, 0.217000f,
    0.246641f, 0.279107f, 0.314625f, 0.353440f, 0.395867f, 0.442200f, 0.492722f,
    0.547864f, 0.608000f, 0.673580f, 0.745071f, 0.823000f, 0.907950f, 1.000000f,
};

inline void ComputeYebisSensitometricParams(float filmic_contrast, float& out_c832,
                                            float& out_c833) noexcept {
    const float c = std::clamp(filmic_contrast, 0.0f, 1.0f);
    const float t = (c > 0.0f) ? std::pow(c, 1.0f / 3.0f) : 0.0f;
    out_c832 = 1.0f + 2.0891273f * t;
    const float scaled = std::clamp(t, 0.0f, 1.0f) / 0.05f;
    const int i0 = std::clamp(static_cast<int>(std::floor(scaled)), 0, 20);
    const int i1 = std::min(i0 + 1, 20);
    const float frac = scaled - static_cast<float>(i0);
    out_c833 = kYebisSensitometricTable[i0] +
               (kYebisSensitometricTable[i1] - kYebisSensitometricTable[i0]) * frac;
}

inline void ComputeYebisHdrAnchor(int tone_type, float tone_factor, float filmic_c, float& out_xa,
                                  float& out_slope, float& out_ya) noexcept {
    constexpr float kYAnchor = 0.45f;
    out_ya = kYAnchor;
    if (tone_type <= 0) {
        out_xa = kYAnchor;
        out_slope = 1.0f;
        return;
    }
    if (tone_type == 1) {
        // Reinhard T(x) = x / (1 + x): T(x_a) = 0.45 => x_a = 0.45 / 0.55, slope = (1 - 0.45)^2.
        out_xa = kYAnchor / (1.0f - kYAnchor);
        out_slope = (1.0f - kYAnchor) * (1.0f - kYAnchor);
        return;
    }
    const float k = std::max(tone_factor, 1e-3f);
    const float fc = std::clamp(filmic_c, 0.0f, 1.0f);
    auto eval_t = [k, fc](float x) noexcept {
        const float ex = std::exp(-k * std::max(6.10351562e-5f, x));
        const float b = 1.0f - fc * ex;
        return b * b * (1.0f - ex);
    };
    float lo = 0.0f;
    float hi = 6.0f;
    for (int it = 0; it < 28; ++it) {
        const float mid = 0.5f * (lo + hi);
        if (eval_t(mid) < kYAnchor) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    const float x_a = 0.5f * (lo + hi);
    const float eps = 1e-3f;
    const float slope = (eval_t(x_a + eps) - eval_t(std::max(x_a - eps, 1e-4f))) / (2.0f * eps);
    out_xa = x_a;
    out_slope = std::clamp(slope, 0.25f, 3.0f);
}

} // namespace

NativePostFx::NativePostFx(const Instance& instance_, Scheduler& scheduler_,
                           VideoCore::TextureCache& texture_cache_,
                           VideoCore::BufferCache& buffer_cache_, Runtime& runtime_,
                           AsyncComputeQueue* async_compute_)
    : instance(instance_), scheduler(scheduler_), texture_cache(texture_cache_),
      buffer_cache(buffer_cache_), runtime(runtime_), async_compute(async_compute_) {
    if (instance.IsLegacyAmdProprietaryGcn()) {
        const char* env = std::getenv("BB_NATIVE_POSTFX");
        if (!env || env[0] != '1') {
            BbSettings::Get().native_postfx.store(false, std::memory_order_relaxed);
            std::printf(
                "NativePostFX: Legacy AMD GCN Windows driver (amdvlk <= 2.0.279, Polaris/Vega) "
                "detected; defaulting PostFX to Yebis2 (refs #39/#93/#113; set "
                "BB_NATIVE_POSTFX=1 or toggle in menu to test NativePostFX)\n");
        }
    }
}

bool NativePostFx::AsyncBloomEnabled() noexcept {
    static const bool enabled = [] {
        if (const char* env = std::getenv("BB_ASYNC_POSTFX_BLOOM")) {
            return env[0] != '0';
        }
#ifdef _WIN32
        // S6-5: Splitting Graphics twice (3 vkQueueSubmits) to hide a 0.08-0.18 ms bloom chain
        // costs ~0.15-0.45 ms of Windows WDDM kernel submit overhead on CPU-bound systems.
        return false;
#else
        return BbThreads::Available() > 8u;
#endif
    }();
    return enabled;
}

bool NativePostFx::PostFxFusionEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_POSTFX_FUSION");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

NativePostFx::~NativePostFx() {
    if (async_compute) {
        async_compute->WaitIdle(scheduler);
    }
    if (hist_buf != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance.GetAllocator(), hist_buf, hist_alloc);
        hist_buf = VK_NULL_HANDLE;
        hist_alloc = VK_NULL_HANDLE;
    }
    if (exp_state_buf != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance.GetAllocator(), exp_state_buf, exp_state_alloc);
        exp_state_buf = VK_NULL_HANDLE;
        exp_state_alloc = VK_NULL_HANDLE;
    }
}

void NativePostFx::InvalidateNativeHdrOutput() {
    pending_native_hdr_fast.store(false, std::memory_order_relaxed);
    std::scoped_lock lock{native_hdr_mutex};
    pending_native_hdr = {};
}

NativePostFx::NativeHdrOutput NativePostFx::ConsumeNativeHdrOutput() {
    pending_native_hdr_fast.store(false, std::memory_order_relaxed);
    std::scoped_lock lock{native_hdr_mutex};
    NativeHdrOutput out = pending_native_hdr;
    pending_native_hdr = {};
    return out;
}

void NativePostFx::ReleaseDisabledTargets() {
    const auto& settings = BbSettings::Get();
    const bool native_on = BbSettings::NativePostFxActive();
    const bool bloom_enabled =
        native_on && settings.effects[7].load(std::memory_order_relaxed) &&
        (settings.native_bloom_intensity.load(std::memory_order_relaxed) > 1e-4f);
    const bool ssgi_enabled = BbSettings::EffectiveSsgiPercent() > 0;
    const bool mb_debug = settings.native_mb_debug_vis.load(std::memory_order_relaxed);
    const bool mb_enabled =
        native_on &&
        ((settings.effects[2].load(std::memory_order_relaxed) &&
          (settings.motion_blur_camera.load(std::memory_order_relaxed) > 0 ||
           settings.motion_blur_object.load(std::memory_order_relaxed) > 0)) ||
         mb_debug);
    const bool dof_enabled =
        native_on && settings.effects[1].load(std::memory_order_relaxed) && !mb_debug;
    const bool native_hdr_enabled =
        native_on && settings.hdr_swapchain_active.load(std::memory_order_relaxed) &&
        settings.hdr_native.load(std::memory_order_relaxed);
    const bool fire_haze_enabled =
        native_on && settings.fire_heat_haze.load(std::memory_order_relaxed);

    const bool drop_bloom = !bloom_enabled && (bool(bloom_pyramid) || bool(bloom_up_pyramid));
    const bool drop_ssgi = !ssgi_enabled &&
                           (bool(ssgi_rad_pyramid) || bool(ssgi_raw_img) ||
                            bool(ssgi_denoise_img) || bool(ssgi_norm_img));
    const bool drop_mb = !mb_enabled && (bool(mb_vel_img) || bool(mb_tile_max_img) || bool(mb_color_img));
    const bool drop_dof = !dof_enabled && (bool(dof_coc_img) || bool(dof_bokeh_img) || bool(dof_color_img));
    const bool drop_hdr =
        !native_hdr_enabled &&
        (bool(native_hdr_img) || bool(pre_hud_sdr_img) || bool(pre_hud_copy_img));
    const bool drop_haze = !fire_haze_enabled && bool(fire_haze_hdr);
    if (!drop_bloom && !drop_ssgi && !drop_mb && !drop_dof && !drop_hdr && !drop_haze) {
        return;
    }

    if (drop_hdr) {
        InvalidateNativeHdrOutput();
    }
    scheduler.Finish();
    if (async_compute) {
        async_compute->WaitIdle(scheduler);
    }
    if (drop_bloom) {
        for (auto& view : bloom_mip_views) {
            view.reset();
        }
        for (auto& view : bloom_up_mip_views) {
            view.reset();
        }
        bloom_pyramid = VideoCore::HostImage{};
        bloom_up_pyramid = VideoCore::HostImage{};
        bloom_mip_extents = {};
        bloom_base_w = bloom_base_h = 0u;
        bloom_mip_count = 0u;
    }
    if (drop_ssgi) {
        ssgi_rad_full_view.reset();
        for (auto& mv : ssgi_rad_mip_views) {
            mv.reset();
        }
        ssgi_raw_view.reset();
        ssgi_denoise_view.reset();
        ssgi_norm_view.reset();
        ssgi_rad_pyramid = VideoCore::HostImage{};
        ssgi_raw_img = VideoCore::HostImage{};
        ssgi_denoise_img = VideoCore::HostImage{};
        ssgi_norm_img = VideoCore::HostImage{};
        ssgi_rad_mip_extents = {};
        ssgi_rad_mips = 0u;
        ssgi_half_extent = vk::Extent2D{0u, 0u};
    }
    if (drop_mb) {
        mb_vel_view.reset();
        mb_tile_max_view.reset();
        mb_color_view.reset();
        mb_vel_img = VideoCore::HostImage{};
        mb_tile_max_img = VideoCore::HostImage{};
        mb_color_img = VideoCore::HostImage{};
        mb_vel_extent = vk::Extent2D{0u, 0u};
        mb_tile_extent = vk::Extent2D{0u, 0u};
        mb_color_extent = vk::Extent2D{0u, 0u};
    }
    if (drop_dof) {
        dof_coc_view.reset();
        dof_bokeh_view.reset();
        dof_color_view.reset();
        dof_coc_img = VideoCore::HostImage{};
        dof_bokeh_img = VideoCore::HostImage{};
        dof_color_img = VideoCore::HostImage{};
        dof_half_extent = vk::Extent2D{0u, 0u};
        dof_full_extent = vk::Extent2D{0u, 0u};
    }
    if (drop_hdr) {
        native_hdr_view.reset();
        pre_hud_sdr_view.reset();
        pre_hud_copy_view.reset();
        native_hdr_img = VideoCore::HostImage{};
        pre_hud_sdr_img = VideoCore::HostImage{};
        pre_hud_copy_img = VideoCore::HostImage{};
        pre_hud_copy_format = vk::Format::eUndefined;
        native_hdr_extent = vk::Extent2D{0u, 0u};
    }
    if (drop_haze) {
        fire_haze_hdr_view.reset();
        fire_haze_hdr = VideoCore::HostImage{};
        fire_haze_extent = vk::Extent2D{0u, 0u};
        FireHeatHazeTracker::Get().Clear();
    }
}

bool NativePostFx::EnsureInit() {
    if (initialized) {
        return true;
    }
    if (init_failed) {
        return false;
    }

    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    // 1. Linear clamp-to-edge sampler shared across histogram, scene, and 3D LUT,
    //    plus linear clamp-to-transparent-black sampler for the Bloom pyramid (exact PS4 Yebis2
    //    EGPUSSF_ADDRESS_BORDERBLACK = 0 verified from boot.bin 0xc70e54, 0xbfa4f6, 0xbfab20,
    //    0xbfd075 & 0xc0128e — prevents bright sky/lights at screen edges from mirroring out).
    linear_sampler = Check<"create native postfx sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = 0.0f,
    }));
    trilinear_sampler = Check<"create native postfx trilinear sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = VK_LOD_CLAMP_NONE,
    }));
    bloom_border_sampler = Check<"create native postfx bloom border sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToBorder,
        .addressModeV = vk::SamplerAddressMode::eClampToBorder,
        .addressModeW = vk::SamplerAddressMode::eClampToBorder,
        .maxLod = 0.0f,
        .borderColor = vk::BorderColor::eFloatTransparentBlack,
    }));

    // 2. 1x1x1 dummy 3D image for binding 1 when a scene has no active 3D LUT.
    dummy_lut3d = VideoCore::HostImage(device, allocator);
    dummy_lut3d.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e3D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {1, 1, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    dummy_lut3d_view = Check<"create dummy 3d lut view">(device.createImageViewUnique({
        .image = vk::Image(dummy_lut3d),
        .viewType = vk::ImageViewType::e3D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    const bool share_async = async_compute && async_compute->Available();
    const std::array<u32, 2> share_families{
        instance.GetGraphicsQueueFamilyIndex(),
        share_async ? async_compute->QueueFamilyIndex() : instance.GetGraphicsQueueFamilyIndex(),
    };

    // 2b. 1x1 dummy 2D black image for binding 5 when Bloom is disabled.
    dummy_black_2d = VideoCore::HostImage(device, allocator);
    dummy_black_2d.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {1, 1, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = share_async ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = share_async ? 2u : 0u,
        .pQueueFamilyIndices = share_async ? share_families.data() : nullptr,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    dummy_black_2d_view = Check<"create dummy black 2d view">(device.createImageViewUnique({
        .image = vk::Image(dummy_black_2d),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    // 3. Device-local SSBOs for 256-bin luminance histogram and persistent adapted exposure.
    auto make_ssbo = [&](VkDeviceSize bytes, VkBuffer& out_buf, VmaAllocation& out_alloc) -> bool {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = share_async ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
        bci.queueFamilyIndexCount = share_async ? 2u : 0u;
        bci.pQueueFamilyIndices = share_async ? share_families.data() : nullptr;
        VmaAllocationCreateInfo aci{};
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        return vmaCreateBuffer(allocator, &bci, &aci, &out_buf, &out_alloc, nullptr) == VK_SUCCESS;
    };
    if (!make_ssbo(kHistBufBytes, hist_buf, hist_alloc) ||
        !make_ssbo(kExpStateBufBytes, exp_state_buf, exp_state_alloc)) {
        init_failed = true;
        return false;
    }

    // 4. Compute pipeline 1: 256-bin log2 luminance histogram.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        hist_ds_layout = Check<"create postfx hist ds layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(HistPush),
        };
        const vk::DescriptorSetLayout dsl = *hist_ds_layout;
        hist_layout = Check<"create postfx hist layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_LUMA_HIST_COMP, device);
        hist_pipeline = Check<"create postfx hist pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *hist_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5. Compute pipeline 2: true-dt Auto-Exposure reduction & EV adaptation.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        auto_exp_ds_layout =
            Check<"create postfx auto_exp ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(AutoExpPush),
        };
        const vk::DescriptorSetLayout dsl = *auto_exp_ds_layout;
        auto_exp_layout = Check<"create postfx auto_exp layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_AUTO_EXP_COMP, device);
        auto_exp_pipeline = Check<"create postfx auto_exp pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *auto_exp_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5b. Compute pipeline 3: FP16 13-tap Jimenez Bloom Downsample (prefilter + Fused AutoExp Hist).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        bloom_down_ds_layout =
            Check<"create postfx bloom_down ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(BloomDownPush),
        };
        const vk::DescriptorSetLayout dsl = *bloom_down_ds_layout;
        bloom_down_layout = Check<"create postfx bloom_down layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_BLOOM_DOWN_COMP, device);
        bloom_down_pipeline = Check<"create postfx bloom_down pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *bloom_down_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5c. Compute pipeline 4: FP16 9-tap Tent Bloom Upsample & Progressive Combine.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        bloom_up_ds_layout =
            Check<"create postfx bloom_up ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(BloomUpPush),
        };
        const vk::DescriptorSetLayout dsl = *bloom_up_ds_layout;
        bloom_up_layout = Check<"create postfx bloom_up layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_BLOOM_UP_COMP, device);
        bloom_up_pipeline = Check<"create postfx bloom_up pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *bloom_up_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5d. Compute pipeline 5: Half-res Combined Camera + Object Velocity Map + Tile-Max Reduction.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eUniformBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        mb_vel_ds_layout =
            Check<"create postfx mb_vel ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::DescriptorSetLayout dsl = *mb_vel_ds_layout;
        mb_vel_layout = Check<"create postfx mb_vel layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_MB_VEL_COMP, device);
        mb_vel_pipeline = Check<"create postfx mb_vel pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *mb_vel_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5e. Compute pipeline 6: Full-res 16-tap Bilateral IGN Motion Blur (with 3x3 Tile Early-Out).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 5> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        mb_blur_ds_layout =
            Check<"create postfx mb_blur ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(MbBlurPush),
        };
        const vk::DescriptorSetLayout dsl = *mb_blur_ds_layout;
        mb_blur_layout = Check<"create postfx mb_blur layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_MB_BLUR_COMP, device);
        mb_blur_pipeline = Check<"create postfx mb_blur pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *mb_blur_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5c. Compute pipeline: Step 4 DoF Half-Res CoC + Karis Pre-Filter.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 5> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eUniformBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        dof_coc_ds_layout =
            Check<"create postfx dof_coc ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::DescriptorSetLayout dsl = *dof_coc_ds_layout;
        dof_coc_layout = Check<"create postfx dof_coc layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_DOF_COC_COMP, device);
        dof_coc_pipeline = Check<"create postfx dof_coc pipeline">(device.createComputePipelineUnique(
            {}, {
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = cs,
                              .pName = "main"},
                    .layout = *dof_coc_layout,
                }));
        device.destroyShaderModule(cs);
    }

    // 5d. Compute pipeline: Step 4 DoF Half-Res 24-Tap Vogel Disk Bokeh Gather.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        dof_bokeh_ds_layout =
            Check<"create postfx dof_bokeh ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(DofBokehPush),
        };
        const vk::DescriptorSetLayout dsl = *dof_bokeh_ds_layout;
        dof_bokeh_layout =
            Check<"create postfx dof_bokeh layout">(device.createPipelineLayoutUnique({
                .setLayoutCount = 1,
                .pSetLayouts = &dsl,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pc_range,
            }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_DOF_BOKEH_COMP, device);
        dof_bokeh_pipeline =
            Check<"create postfx dof_bokeh pipeline">(device.createComputePipelineUnique(
                {}, {
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = cs,
                                  .pName = "main"},
                        .layout = *dof_bokeh_layout,
                    }));
        device.destroyShaderModule(cs);
    }

    // 5e. Compute pipeline: Step 4 DoF Full-Res Bilateral Composite.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 7> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eUniformBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        dof_comp_ds_layout =
            Check<"create postfx dof_comp ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::DescriptorSetLayout dsl = *dof_comp_ds_layout;
        dof_comp_layout = Check<"create postfx dof_comp layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_DOF_COMP_COMP, device);
        dof_comp_pipeline =
            Check<"create postfx dof_comp pipeline">(device.createComputePipelineUnique(
                {}, {
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = cs,
                                  .pName = "main"},
                        .layout = *dof_comp_layout,
                    }));
        device.destroyShaderModule(cs);
    }

    // 6. Graphics pipeline layout & shader modules for Tonemap + Bloom + 3D LUT + CA + Vignette + TrueBlack.
    {
        const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eUniformBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};
        tonemap_ds_layout =
            Check<"create postfx tonemap ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::DescriptorSetLayout dsl = *tonemap_ds_layout;
        tonemap_layout = Check<"create postfx tonemap layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
        }));
        tonemap_vs = vk::UniqueShaderModule(CompileSPV(FULLSCREEN_VERT, device), device);
        tonemap_fs = vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_TONEMAP_FRAG, device), device);
        tonemap_hdr_fs =
            vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_TONEMAP_HDR_FRAG, device), device);
    }

    // 6b. Fused 3-in-1 Graphics pipeline layout & fragment shader (MotionBlur + DoF + Tonemap/LUT).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 12> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eUniformBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 6,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 7,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 8,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 9,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 10,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 11,
             .descriptorType = vk::DescriptorType::eUniformBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};
        tonemap_fused_ds_layout = Check<"create postfx tonemap_fused ds layout">(
            device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(FusedPostPush),
        };
        const vk::DescriptorSetLayout dsl = *tonemap_fused_ds_layout;
        tonemap_fused_layout =
            Check<"create postfx tonemap_fused layout">(device.createPipelineLayoutUnique({
                .setLayoutCount = 1,
                .pSetLayouts = &dsl,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pc_range,
            }));
        tonemap_fused_fs =
            vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_TONEMAP_FUSED_FRAG, device), device);
        tonemap_fused_hdr_fs = vk::UniqueShaderModule(
            CompileSPV(NATIVE_POSTFX_TONEMAP_FUSED_HDR_FRAG, device), device);
    }

    // 7. Vulkan 1.3 SSGI v3.5 pipelines (LDS 4-Mip SPD + OctNormal + 2x1 Checkerboard HBIL + Upsample).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 9> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 6,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 7,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 8,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        ssgi_prefilter_ds_layout =
            Check<"create postfx ssgi_prefilter ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(SsgiPrefilterPush),
        };
        const vk::DescriptorSetLayout dsl = *ssgi_prefilter_ds_layout;
        ssgi_prefilter_layout =
            Check<"create postfx ssgi_prefilter layout">(device.createPipelineLayoutUnique({
                .setLayoutCount = 1,
                .pSetLayouts = &dsl,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pc_range,
            }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_SSGI_PREFILTER_COMP, device);
        ssgi_prefilter_pipeline =
            Check<"create postfx ssgi_prefilter pipeline">(device.createComputePipelineUnique(
                {}, {
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = cs,
                                  .pName = "main"},
                        .layout = *ssgi_prefilter_layout,
                    }));
        device.destroyShaderModule(cs);
    }
    {
        const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        ssgi_trace_ds_layout =
            Check<"create postfx ssgi_trace ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(SsgiTracePush),
        };
        const vk::DescriptorSetLayout dsl = *ssgi_trace_ds_layout;
        ssgi_trace_layout =
            Check<"create postfx ssgi_trace layout">(device.createPipelineLayoutUnique({
                .setLayoutCount = 1,
                .pSetLayouts = &dsl,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pc_range,
            }));
        const vk::ShaderModule cs = CompileSPV(NATIVE_POSTFX_SSGI_TRACE_COMP, device);
        ssgi_trace_pipeline =
            Check<"create postfx ssgi_trace pipeline">(device.createComputePipelineUnique(
                {}, {
                        .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = cs,
                                  .pName = "main"},
                        .layout = *ssgi_trace_layout,
                    }));
        device.destroyShaderModule(cs);
    }
    {
        const std::array<vk::DescriptorSetLayoutBinding, 8> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 5,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 6,
             .descriptorType = vk::DescriptorType::eSampler,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
            {.binding = 7,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eFragment},
        }};
        ssgi_upsample_ds_layout =
            Check<"create postfx ssgi_upsample ds layout">(device.createDescriptorSetLayoutUnique({
                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                .bindingCount = u32(bindings.size()),
                .pBindings = bindings.data(),
            }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
            .offset = 0,
            .size = sizeof(SsgiUpsamplePush),
        };
        const vk::DescriptorSetLayout dsl = *ssgi_upsample_ds_layout;
        ssgi_upsample_layout =
            Check<"create postfx ssgi_upsample layout">(device.createPipelineLayoutUnique({
                .setLayoutCount = 1,
                .pSetLayouts = &dsl,
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &pc_range,
            }));
        ssgi_upsample_fs =
            vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_SSGI_UPSAMPLE_FRAG, device), device);
    }

    // 14. 3D Depth-Guarded Bonfire / World-Fire Thermal Heat Haze (fullscreen FP16 copy + instanced
    //     world-space rising thermal plume billboards inside one dynamic rendering pass).
    {
        const vk::Format hdr_fmt = vk::Format::eR16G16B16A16Sfloat;
        const vk::PipelineVertexInputStateCreateInfo vi{};
        const vk::PipelineInputAssemblyStateCreateInfo ia{
            .topology = vk::PrimitiveTopology::eTriangleList,
        };
        const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo rs{
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eCounterClockwise,
            .lineWidth = 1.0f,
        };
        const vk::PipelineMultisampleStateCreateInfo ms{
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
        };
        const std::array<vk::DynamicState, 2> dyn_states{
            vk::DynamicState::eViewport,
            vk::DynamicState::eScissor,
        };
        const vk::PipelineDynamicStateCreateInfo dyn{
            .dynamicStateCount = u32(dyn_states.size()),
            .pDynamicStates = dyn_states.data(),
        };
        const vk::PipelineRenderingCreateInfo rend_info{
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &hdr_fmt,
        };

        // 14a. Fullscreen lossless FP16 copy pipeline
        {
            const std::array<vk::DescriptorSetLayoutBinding, 1> bindings{{
                {.binding = 0,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .descriptorCount = 1,
                 .stageFlags = vk::ShaderStageFlagBits::eFragment},
            }};
            fire_haze_copy_ds_layout = Check<"create postfx fire_haze_copy ds layout">(
                device.createDescriptorSetLayoutUnique({
                    .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                    .bindingCount = u32(bindings.size()),
                    .pBindings = bindings.data(),
                }));
            const vk::DescriptorSetLayout dsl = *fire_haze_copy_ds_layout;
            fire_haze_copy_layout =
                Check<"create postfx fire_haze_copy layout">(device.createPipelineLayoutUnique({
                    .setLayoutCount = 1,
                    .pSetLayouts = &dsl,
                }));
            const auto copy_vs =
                vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_FIRE_HAZE_COPY_VERT, device), device);
            const auto copy_fs =
                vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_FIRE_HAZE_COPY_FRAG, device), device);
            const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
                {.stage = vk::ShaderStageFlagBits::eVertex, .module = *copy_vs, .pName = "main"},
                {.stage = vk::ShaderStageFlagBits::eFragment, .module = *copy_fs, .pName = "main"},
            }};
            const vk::PipelineColorBlendAttachmentState cb_att{
                .blendEnable = VK_FALSE,
                .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                  vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            };
            const vk::PipelineColorBlendStateCreateInfo cb{
                .attachmentCount = 1,
                .pAttachments = &cb_att,
            };
            vk::GraphicsPipelineCreateInfo pci{
                .pNext = &rend_info,
                .stageCount = u32(stages.size()),
                .pStages = stages.data(),
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vp,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pColorBlendState = &cb,
                .pDynamicState = &dyn,
                .layout = *fire_haze_copy_layout,
            };
            fire_haze_copy_pipeline = Check<"create postfx fire_haze_copy pipeline">(
                device.createGraphicsPipelineUnique({}, pci));
        }

        // 14b. Instanced 3D thermal plume refraction pipeline
        {
            const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
                {.binding = 0,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .descriptorCount = 1,
                 .stageFlags =
                     vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment},
                {.binding = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .descriptorCount = 1,
                 .stageFlags = vk::ShaderStageFlagBits::eFragment},
                {.binding = 2,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .descriptorCount = 1,
                 .stageFlags = vk::ShaderStageFlagBits::eFragment},
                {.binding = 3,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .descriptorCount = 1,
                 .stageFlags = vk::ShaderStageFlagBits::eFragment},
            }};
            fire_haze_plume_ds_layout = Check<"create postfx fire_haze_plume ds layout">(
                device.createDescriptorSetLayoutUnique({
                    .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                    .bindingCount = u32(bindings.size()),
                    .pBindings = bindings.data(),
                }));
            const vk::DescriptorSetLayout dsl = *fire_haze_plume_ds_layout;
            fire_haze_plume_layout =
                Check<"create postfx fire_haze_plume layout">(device.createPipelineLayoutUnique({
                    .setLayoutCount = 1,
                    .pSetLayouts = &dsl,
                }));
            const auto plume_vs =
                vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_FIRE_HAZE_VERT, device), device);
            const auto plume_fs =
                vk::UniqueShaderModule(CompileSPV(NATIVE_POSTFX_FIRE_HAZE_FRAG, device), device);
            const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
                {.stage = vk::ShaderStageFlagBits::eVertex, .module = *plume_vs, .pName = "main"},
                {.stage = vk::ShaderStageFlagBits::eFragment, .module = *plume_fs, .pName = "main"},
            }};
            const vk::PipelineColorBlendAttachmentState cb_att{
                .blendEnable = VK_TRUE,
                .srcColorBlendFactor = vk::BlendFactor::eSrcAlpha,
                .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
                .colorBlendOp = vk::BlendOp::eAdd,
                .srcAlphaBlendFactor = vk::BlendFactor::eZero,
                .dstAlphaBlendFactor = vk::BlendFactor::eOne,
                .alphaBlendOp = vk::BlendOp::eAdd,
                .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                  vk::ColorComponentFlagBits::eB,
            };
            const vk::PipelineColorBlendStateCreateInfo cb{
                .attachmentCount = 1,
                .pAttachments = &cb_att,
            };
            vk::GraphicsPipelineCreateInfo pci{
                .pNext = &rend_info,
                .stageCount = u32(stages.size()),
                .pStages = stages.data(),
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vp,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pColorBlendState = &cb,
                .pDynamicState = &dyn,
                .layout = *fire_haze_plume_layout,
            };
            fire_haze_plume_pipeline = Check<"create postfx fire_haze_plume pipeline">(
                device.createGraphicsPipelineUnique({}, pci));
        }
    }

    initialized = true;
    return true;
}

namespace {
inline bool ExtentMatches(const VideoCore::HostImage& img, u32 w, u32 h) noexcept {
    return bool(img) && img.image_ci.extent.width == w && img.image_ci.extent.height == h;
}
} // namespace

bool NativePostFx::EnsureBloomPyramid(u32 hdr_w, u32 hdr_h) {
    // Half-res base (1280x720 @ 1440p, 8 mips down to 1/256 screen = 10x5) on standard GPUs so
    // every Jimenez 13-tap downsample step is an exact overlapping 2x pass while covering all 7
    // distinct PS4 Yebis2 glare scales (1/4..1/256 for GlareNumLevels = 8) on Async Compute.
    // Low-VRAM GPUs keep quarter-res (7 mips = 1/4..1/256 @ 1080p/1440p).
    static const bool s_allow_half_res = []() {
        const char* env = std::getenv("BB_BLOOM_HALF_RES");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    const int dbg_bloom_res = BbSettings::Get().dbg_npfx_bloom_res.load(std::memory_order_relaxed);
    const bool use_half_res =
        (dbg_bloom_res == 2)
            ? true
            : ((dbg_bloom_res == 1) ? false : (s_allow_half_res && !instance.IsLowVramDevice()));
    const u32 div = use_half_res ? 2u : ((hdr_w > 1280u || hdr_h > 720u) ? 4u : 2u);
    const u32 base_w = std::max(hdr_w / div, 16u);
    const u32 base_h = std::max(hdr_h / div, 16u);
    u32 max_valid_mips = 1u;
    for (u32 dim = std::max(base_w, base_h); dim > 1u; dim >>= 1u) {
        ++max_valid_mips;
    }
    const u32 desired_mips =
        (div == 2u) ? ((hdr_w > 1280u || hdr_h > 720u) ? 8u : 7u)
                    : ((hdr_w > 1280u || hdr_h > 720u) ? 7u : 6u);
    const u32 target_mips = std::clamp(desired_mips, 2u, std::min(max_valid_mips, kMaxBloomMips));
    if (ExtentMatches(bloom_pyramid, base_w, base_h) &&
        ExtentMatches(bloom_up_pyramid, base_w, base_h) &&
        bloom_pyramid.image_ci.mipLevels == target_mips &&
        bloom_up_pyramid.image_ci.mipLevels == target_mips && bloom_mip_count == target_mips &&
        bloom_half_res == (div == 2u)) {
        return true;
    }

    scheduler.Finish();
    if (async_compute) {
        async_compute->WaitIdle(scheduler);
    }
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();
    const bool share_async = async_compute && async_compute->Available();
    const std::array<u32, 2> share_families{
        instance.GetGraphicsQueueFamilyIndex(),
        share_async ? async_compute->QueueFamilyIndex() : instance.GetGraphicsQueueFamilyIndex(),
    };
    for (auto& v : bloom_mip_views) {
        v.reset();
    }
    for (auto& v : bloom_up_mip_views) {
        v.reset();
    }
    bloom_mip_extents = {};
    const vk::ImageCreateInfo pyramid_ci{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {base_w, base_h, 1},
        .mipLevels = target_mips,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .sharingMode = share_async ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = share_async ? 2u : 0u,
        .pQueueFamilyIndices = share_async ? share_families.data() : nullptr,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    bloom_pyramid = VideoCore::HostImage(device, allocator);
    bloom_pyramid.Create(pyramid_ci);
    bloom_up_pyramid = VideoCore::HostImage(device, allocator);
    bloom_up_pyramid.Create(pyramid_ci);
    u32 mw = base_w;
    u32 mh = base_h;
    for (u32 i = 0; i < target_mips; ++i) {
        bloom_mip_extents[i] = vk::Extent2D{mw, mh};
        bloom_mip_views[i] = Check<"create bloom mip view">(device.createImageViewUnique({
            .image = vk::Image(bloom_pyramid),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, i, 1, 0, 1},
        }));
        bloom_up_mip_views[i] = Check<"create bloom up mip view">(device.createImageViewUnique({
            .image = vk::Image(bloom_up_pyramid),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, i, 1, 0, 1},
        }));
        mw = std::max(mw / 2u, 1u);
        mh = std::max(mh / 2u, 1u);
    }
    bloom_base_w = base_w;
    bloom_base_h = base_h;
    bloom_mip_count = target_mips;
    bloom_half_res = (div == 2u);
    return true;
}

bool NativePostFx::EnsureSsgiTargets(u32 hdr_w, u32 hdr_h) {
    const u32 half_w = std::max(hdr_w / 2u, 16u);
    const u32 half_h = std::max(hdr_h / 2u, 16u);
    if (ExtentMatches(ssgi_rad_pyramid, half_w, half_h) && ssgi_rad_mips >= 1u &&
        ExtentMatches(ssgi_raw_img, half_w, half_h) &&
        ExtentMatches(ssgi_denoise_img, half_w, half_h) &&
        ExtentMatches(ssgi_norm_img, half_w, half_h)) {
        return true;
    }

    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    // 4-mip radiance+depth pyramid (1/2, 1/4, 1/8, 1/16) built in a single LDS SPD dispatch.
    u32 mips = 1u;
    std::array<vk::Extent2D, kSsgiPyramidMips> mip_ext{};
    mip_ext[0] = vk::Extent2D{half_w, half_h};
    u32 mw = half_w;
    u32 mh = half_h;
    while (mips < kSsgiPyramidMips && (mw > 1u || mh > 1u)) {
        mw = std::max(mw >> 1u, 1u);
        mh = std::max(mh >> 1u, 1u);
        mip_ext[mips] = vk::Extent2D{mw, mh};
        ++mips;
    }
    for (u32 m = mips; m < kSsgiPyramidMips; ++m) {
        mip_ext[m] = mip_ext[mips - 1u];
    }

    ssgi_rad_full_view.reset();
    for (auto& mv : ssgi_rad_mip_views) {
        mv.reset();
    }
    ssgi_rad_pyramid = VideoCore::HostImage(device, allocator);
    ssgi_rad_pyramid.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {half_w, half_h, 1},
        .mipLevels = mips,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    ssgi_rad_full_view = Check<"create ssgi rad pyramid view">(device.createImageViewUnique({
        .image = vk::Image(ssgi_rad_pyramid),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, mips, 0, 1},
    }));
    for (u32 m = 0u; m < mips; ++m) {
        ssgi_rad_mip_views[m] = Check<"create ssgi rad mip view">(device.createImageViewUnique({
            .image = vk::Image(ssgi_rad_pyramid),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, m, 1, 0, 1},
        }));
    }

    auto make_img = [&](VideoCore::HostImage& img, vk::UniqueImageView& view, u32 w, u32 h,
                        vk::Format fmt = vk::Format::eR16G16B16A16Sfloat) {
        view.reset();
        img = VideoCore::HostImage(device, allocator);
        img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = fmt,
            .extent = {w, h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check<"create ssgi target view">(device.createImageViewUnique({
            .image = vk::Image(img),
            .viewType = vk::ImageViewType::e2D,
            .format = fmt,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    };
    make_img(ssgi_raw_img, ssgi_raw_view, half_w, half_h);
    make_img(ssgi_denoise_img, ssgi_denoise_view, half_w, half_h);
    make_img(ssgi_norm_img, ssgi_norm_view, half_w, half_h, vk::Format::eR16G16Sfloat);
    ssgi_rad_mip_extents = mip_ext;
    ssgi_rad_mips = mips;
    ssgi_half_extent = vk::Extent2D{half_w, half_h};
    return true;
}

vk::Pipeline NativePostFx::GetOrCreateSsgiUpsamplePipeline(vk::Format color_format) {
    if (const auto it = ssgi_upsample_pipelines.find(color_format);
        it != ssgi_upsample_pipelines.end()) {
        return *it->second;
    }
    const vk::Device device = instance.GetDevice();
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex, .module = *tonemap_vs, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment,
         .module = *ssgi_upsample_fs,
         .pName = "main"},
    }};
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo rs{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    // Hardware pure additive blend: dst_rgb = dst_rgb + src_rgb (preserve dst_a untouched).
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = vk::BlendFactor::eOne,
        .dstColorBlendFactor = vk::BlendFactor::eOne,
        .colorBlendOp = vk::BlendOp::eAdd,
        .srcAlphaBlendFactor = vk::BlendFactor::eZero,
        .dstAlphaBlendFactor = vk::BlendFactor::eOne,
        .alphaBlendOp = vk::BlendOp::eAdd,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = 1,
        .pAttachments = &cb_att,
    };
    const std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = u32(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rend_info{
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    vk::GraphicsPipelineCreateInfo pci{
        .pNext = &rend_info,
        .stageCount = u32(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = *ssgi_upsample_layout,
    };
    auto pipe = Check<"create ssgi upsample pipeline">(device.createGraphicsPipelineUnique({}, pci));
    const vk::Pipeline handle = *pipe;
    ssgi_upsample_pipelines.emplace(color_format, std::move(pipe));
    return handle;
}

void NativePostFx::ExecuteHalfResSsgi(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                                      vk::ImageView g0_view, vk::ImageView depth_view,
                                      vk::ImageView g2_view, vk::ImageView normal_view,
                                      const vk::DescriptorBufferInfo& ssbo2_info,
                                      u32 d1_dword_offset, vk::Image proxy_img, u32 proxy_w,
                                      u32 proxy_h, vk::ImageLayout depth_layout,
                                      vk::ImageLayout g0_layout, vk::ImageLayout g2_layout,
                                      vk::ImageLayout normal_layout) {
    const float ssgi_intensity = float(BbSettings::EffectiveSsgiPercent()) * 0.01f;
    if (ssgi_intensity <= 1e-4f) {
        return;
    }
    if (!EnsureInit()) {
        return;
    }
    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 64u && proxy_h >= 64u);
    const u32 w = use_proxy ? proxy_w : hdr_image.info.size.width;
    const u32 h = use_proxy ? proxy_h : hdr_image.info.size.height;
    if (w < 64u || h < 64u || !hdr_view || !g0_view || !depth_view || !g2_view ||
        !ssbo2_info.buffer) {
        return;
    }
    if (!EnsureSsgiTargets(w, h)) {
        return;
    }
    const vk::Pipeline up_pipe = GetOrCreateSsgiUpsamplePipeline(hdr_image.info.pixel_format);
    if (!up_pipe) {
        return;
    }

    scheduler.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Def_Ssgi);

    // Transition post-fog HDR target to ShaderReadOnlyOptimal for Pass 1 4-mip radiance SPD.
    if (!use_proxy) {
        runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }

    const vk::Image rad_img = vk::Image(ssgi_rad_pyramid);
    const vk::ImageView rad_full_v = *ssgi_rad_full_view;
    const u32 mips = ssgi_rad_mips;
    std::array<vk::ImageView, kSsgiPyramidMips> rad_mv{};
    for (u32 m = 0u; m < kSsgiPyramidMips; ++m) {
        rad_mv[m] = *ssgi_rad_mip_views[std::min(m, mips - 1u)];
    }
    const auto rad_ext = ssgi_rad_mip_extents;
    const vk::Image raw_img = vk::Image(ssgi_raw_img);
    const vk::ImageView raw_view = *ssgi_raw_view;
    const vk::Image denoise_img = vk::Image(ssgi_denoise_img);
    const vk::ImageView denoise_view = *ssgi_denoise_view;
    const vk::Image norm_half_img = vk::Image(ssgi_norm_img);
    const vk::ImageView norm_half_view = *ssgi_norm_view;
    const vk::Extent2D half_ext = ssgi_half_extent;
    const vk::Sampler samp = *linear_sampler;
    const vk::Sampler tri_samp = *trilinear_sampler;
    const vk::Pipeline pf_pipe = *ssgi_prefilter_pipeline;
    const vk::PipelineLayout pf_layout = *ssgi_prefilter_layout;
    const vk::Pipeline tr_pipe = *ssgi_trace_pipeline;
    const vk::PipelineLayout tr_layout = *ssgi_trace_layout;
    const vk::PipelineLayout up_layout = *ssgi_upsample_layout;

    const bool has_norm = (normal_view != VK_NULL_HANDLE);
    const vk::ImageView norm_v = has_norm ? normal_view : g0_view;
    const vk::ImageLayout norm_l = has_norm ? normal_layout : g0_layout;
    const u32 norm_flag = has_norm ? 1u : 0u;

    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A71FE02ULL, half_ext.width, half_ext.height, mips),
                   [half_ext, mips] {
                       return fmt::format(
                           "NativePostFX: SSGI v3.5 {}x{} ({} mips, 2x1 CB) [VULKAN-NATIVE]",
                           half_ext.width, half_ext.height, mips);
                   });
    }

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange all_mips{vk::ImageAspectFlagBits::eColor, 0u, mips, 0u, 1u};
        const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};

        std::array<vk::ImageMemoryBarrier2, 5> to_gen{};
        u32 pre_n = 0u;
        if (use_proxy) {
            to_gen[pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = proxy_img,
                .subresourceRange = one_range,
            };
        }
        to_gen[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = rad_img,
            .subresourceRange = all_mips,
        };
        to_gen[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = raw_img,
            .subresourceRange = one_range,
        };
        to_gen[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = denoise_img,
            .subresourceRange = one_range,
        };
        to_gen[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = norm_half_img,
            .subresourceRange = one_range,
        };
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = pre_n, .pImageMemoryBarriers = to_gen.data()});

        const vk::DescriptorImageInfo hdr_in{VK_NULL_HANDLE, hdr_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, depth_view, depth_layout};
        const vk::DescriptorImageInfo n_in{VK_NULL_HANDLE, norm_v, norm_l};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo m0_rw{VK_NULL_HANDLE, rad_mv[0], vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo m1_rw{VK_NULL_HANDLE, rad_mv[1], vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo m2_rw{VK_NULL_HANDLE, rad_mv[2], vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo m3_rw{VK_NULL_HANDLE, rad_mv[3], vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo norm_half_gen{VK_NULL_HANDLE, norm_half_view,
                                                    vk::ImageLayout::eGeneral};

        // 1. Single-Pass LDS 4-Mip Radiance+Depth SPD + Half-Res RG16F Oct Normal Pack
        const std::array<vk::WriteDescriptorSet, 9> spd_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &hdr_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &d_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &n_in},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &samp_in},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &m0_rw},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &m1_rw},
            {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &m2_rw},
            {.dstBinding = 7, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &m3_rw},
            {.dstBinding = 8, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &norm_half_gen},
        }};
        const float inv_half_w = 1.0f / float(half_ext.width);
        const float inv_half_h = 1.0f / float(half_ext.height);
        const SsgiPrefilterPush spd_pc{
            rad_ext[0].width, rad_ext[0].height, rad_ext[1].width, rad_ext[1].height,
            rad_ext[2].width, rad_ext[2].height, rad_ext[3].width, rad_ext[3].height,
            inv_half_w,       inv_half_h,        0u,               norm_flag | (mips << 1u),
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pf_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pf_layout, 0, spd_writes);
        cmdbuf.pushConstants(pf_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(spd_pc),
                             &spd_pc);
        cmdbuf.dispatch((half_ext.width + 31u) / 32u, (half_ext.height + 31u) / 32u, 1u);

        const std::array<vk::ImageMemoryBarrier2, 2> post_spd{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                             vk::PipelineStageFlagBits2::eFragmentShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = rad_img,
             .subresourceRange = all_mips},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eGeneral,
             .image = norm_half_img,
             .subresourceRange = one_range},
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(post_spd.size()),
                                 .pImageMemoryBarriers = post_spd.data()});

        // 2. Half-Res 2x1 Checkerboard Workgroup-LDS OctNormal 20-Tap 4-Mip HBIL Trace
        const vk::DescriptorImageInfo rad_all_in{VK_NULL_HANDLE, rad_full_v,
                                                 vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo tri_samp_in{tri_samp, VK_NULL_HANDLE,
                                                  vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo raw_out{VK_NULL_HANDLE, raw_view, vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 6> tr_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &rad_all_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &d_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &norm_half_gen},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &tri_samp_in},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &raw_out},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &ssbo2_info},
        }};
        const SsgiTracePush tr_pc{
            half_ext.width, half_ext.height, d1_dword_offset,
            float(w) / float(std::max(h, 1u)), norm_flag | ((mips - 1u) << 1u),
        };
        const u32 half_gx = (half_ext.width + 15u) / 16u;
        const u32 half_gy = (half_ext.height + 15u) / 16u;
        const u32 cb_gx = (((half_ext.width + 1u) / 2u) + 15u) / 16u;
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, tr_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, tr_layout, 0, tr_writes);
        cmdbuf.pushConstants(tr_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(tr_pc), &tr_pc);
        cmdbuf.dispatch(cb_gx, half_gy, 1u);

        // 3. Checkerboard Reconstruct + Half-Res OctNormal A-Trous Denoiser (ends in raw_img)
        const vk::ImageMemoryBarrier2 raw_to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = raw_img,
            .subresourceRange = one_range,
        };
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &raw_to_read});

        const vk::DescriptorImageInfo m0_in{VK_NULL_HANDLE, rad_mv[0],
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo raw_in_ro{VK_NULL_HANDLE, raw_view,
                                                vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo den_out_rw{VK_NULL_HANDLE, denoise_view,
                                                 vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo den_in_ro{VK_NULL_HANDLE, denoise_view,
                                                vk::ImageLayout::eShaderReadOnlyOptimal};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pf_pipe);

        // Pass 3a (mode=2, 2x1 checkerboard bilateral reconstruct + 2.4-sigma outlier guard): raw -> denoise
        {
            const std::array<vk::WriteDescriptorSet, 9> dn1_writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &raw_in_ro},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &m0_in},
                {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &norm_half_gen},
                {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &samp_in},
                {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &den_out_rw},
                {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &den_out_rw},
                {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &den_out_rw},
                {.dstBinding = 7, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &den_out_rw},
                {.dstBinding = 8, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &norm_half_gen},
            }};
            const SsgiPrefilterPush dn1_pc{
                half_ext.width, half_ext.height, half_ext.width, half_ext.height,
                half_ext.width, half_ext.height, half_ext.width, half_ext.height,
                inv_half_w,     inv_half_h,      2u,             norm_flag,
            };
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pf_layout, 0, dn1_writes);
            cmdbuf.pushConstants(pf_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(dn1_pc),
                                 &dn1_pc);
            cmdbuf.dispatch(half_gx, half_gy, 1u);
        }
        {
            const std::array<vk::ImageMemoryBarrier2, 2> swap1{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eGeneral,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = denoise_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = raw_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(swap1.size()),
                                     .pImageMemoryBarriers = swap1.data()});
        }

        // Pass 3b (mode=3, stride=2): denoise -> raw
        {
            const std::array<vk::WriteDescriptorSet, 9> dn2_writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &den_in_ro},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &m0_in},
                {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &norm_half_gen},
                {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &samp_in},
                {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &raw_out},
                {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &raw_out},
                {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &raw_out},
                {.dstBinding = 7, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &raw_out},
                {.dstBinding = 8, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &norm_half_gen},
            }};
            const SsgiPrefilterPush dn2_pc{
                half_ext.width, half_ext.height, half_ext.width, half_ext.height,
                half_ext.width, half_ext.height, half_ext.width, half_ext.height,
                inv_half_w,     inv_half_h,      3u,             norm_flag,
            };
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pf_layout, 0, dn2_writes);
            cmdbuf.pushConstants(pf_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(dn2_pc),
                                 &dn2_pc);
            cmdbuf.dispatch(half_gx, half_gy, 1u);
        }

        const std::array<vk::ImageMemoryBarrier2, 2> out_ready{{
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
             .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = raw_img,
             .subresourceRange = one_range},
            {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
             .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
             .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
             .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
             .oldLayout = vk::ImageLayout::eGeneral,
             .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
             .image = norm_half_img,
             .subresourceRange = one_range},
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(out_ready.size()),
                                 .pImageMemoryBarriers = out_ready.data()});
    });

    // Transition HDR target back to ColorAttachmentOptimal for Pass 4 additive bounce composite.
    if (!use_proxy) {
        runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                        vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        vk::AccessFlagBits2::eColorAttachmentRead |
                            vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime.FlushBarriers();
    }

    // 4. Full-Res Depth+OctNormal 4-Tap Joint-Bilateral Upsample & Pure Additive Composite
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        if (use_proxy) {
            const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u,
                                                      1u};
            const vk::ImageMemoryBarrier2 hdr_back{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = one_range,
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &hdr_back});
        }

        const vk::DescriptorImageInfo g0_in{VK_NULL_HANDLE, g0_view, g0_layout};
        const vk::DescriptorImageInfo d_in{VK_NULL_HANDLE, depth_view, depth_layout};
        const vk::DescriptorImageInfo g2_in{VK_NULL_HANDLE, g2_view, g2_layout};
        const vk::DescriptorImageInfo raw_in_ro{VK_NULL_HANDLE, raw_view,
                                                vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo m0_in{VK_NULL_HANDLE, rad_mv[0],
                                            vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo n_in{VK_NULL_HANDLE, norm_v, norm_l};
        const vk::DescriptorImageInfo samp_in{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const vk::DescriptorImageInfo norm_half_ro{VK_NULL_HANDLE, norm_half_view,
                                                   vk::ImageLayout::eShaderReadOnlyOptimal};
        const std::array<vk::WriteDescriptorSet, 8> up_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &g0_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &d_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &g2_in},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &raw_in_ro},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &m0_in},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &n_in},
            {.dstBinding = 6, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &samp_in},
            {.dstBinding = 7, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &norm_half_ro},
        }};
        const SsgiUpsamplePush up_pc{
            1.0f / float(half_ext.width),
            1.0f / float(half_ext.height),
            norm_flag,
            ssgi_intensity,
        };
        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, up_pipe);
        cmdbuf.setViewport(0, vk::Viewport{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f});
        cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, {w, h}});
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, up_layout, 0, up_writes);
        cmdbuf.pushConstants(up_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(up_pc),
                             &up_pc);
        cmdbuf.beginRendering({
            .renderArea = {{0, 0}, {w, h}},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_att,
        });
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
    });

    scheduler.BumpDescriptorStateEpoch();
    scheduler.BumpPushConstantsEpoch();
    // Binding `up_pipe` (only Viewport/Scissor dynamic) disturbs all other graphics dynamic
    // states (depth/stencil/cull/blend/colorWriteMask) per Vulkan 1.3 spec Section 10.1.
    scheduler.GetDynamicState().Invalidate();
}

bool NativePostFx::EnsureMotionBlurTargets(u32 hdr_w, u32 hdr_h, bool need_full_color) {
    const u32 vel_w = std::max(hdr_w / 2u, 16u);
    const u32 vel_h = std::max(hdr_h / 2u, 16u);
    const u32 tile_w = (vel_w + 15u) / 16u;
    const u32 tile_h = (vel_h + 15u) / 16u;
    const bool half_ok = ExtentMatches(mb_vel_img, vel_w, vel_h) &&
                         ExtentMatches(mb_tile_max_img, tile_w, tile_h);
    const bool full_ok = !need_full_color || ExtentMatches(mb_color_img, hdr_w, hdr_h);
    if (half_ok && full_ok) {
        return true;
    }

    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    if (!half_ok) {
        mb_vel_view.reset();
        mb_vel_img = VideoCore::HostImage(device, allocator);
        mb_vel_img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .extent = {vel_w, vel_h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        mb_vel_view = Check<"create mb vel view">(device.createImageViewUnique({
            .image = vk::Image(mb_vel_img),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        mb_vel_extent = vk::Extent2D{vel_w, vel_h};

        mb_tile_max_view.reset();
        mb_tile_max_img = VideoCore::HostImage(device, allocator);
        mb_tile_max_img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR32Sfloat,
            .extent = {tile_w, tile_h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        mb_tile_max_view = Check<"create mb tile_max view">(device.createImageViewUnique({
            .image = vk::Image(mb_tile_max_img),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        mb_tile_extent = vk::Extent2D{tile_w, tile_h};
    }

    if (need_full_color && !full_ok) {
        mb_color_view.reset();
        mb_color_img = VideoCore::HostImage(device, allocator);
        mb_color_img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .extent = {hdr_w, hdr_h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     vk::ImageUsageFlagBits::eTransferSrc,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        mb_color_view = Check<"create mb color view">(device.createImageViewUnique({
            .image = vk::Image(mb_color_img),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        mb_color_extent = vk::Extent2D{hdr_w, hdr_h};
    }
    return true;
}

bool NativePostFx::EnsureDofTargets(u32 hdr_w, u32 hdr_h, bool need_full_color) {
    const u32 half_w = std::max(hdr_w / 2u, 16u);
    const u32 half_h = std::max(hdr_h / 2u, 16u);
    const bool half_ok = ExtentMatches(dof_coc_img, half_w, half_h) &&
                         ExtentMatches(dof_bokeh_img, half_w, half_h);
    const bool full_ok = !need_full_color || ExtentMatches(dof_color_img, hdr_w, hdr_h);
    if (half_ok && full_ok) {
        return true;
    }

    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    auto create_rgba16f = [&](VideoCore::HostImage& img, vk::UniqueImageView& view, u32 w, u32 h) {
        view.reset();
        img = VideoCore::HostImage(device, allocator);
        img.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .extent = {w, h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     vk::ImageUsageFlagBits::eTransferSrc,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check<"create dof target view">(device.createImageViewUnique({
            .image = vk::Image(img),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR16G16B16A16Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    };

    if (!half_ok) {
        create_rgba16f(dof_coc_img, dof_coc_view, half_w, half_h);
        create_rgba16f(dof_bokeh_img, dof_bokeh_view, half_w, half_h);
        dof_half_extent = vk::Extent2D{half_w, half_h};
    }
    if (need_full_color && !full_ok) {
        create_rgba16f(dof_color_img, dof_color_view, hdr_w, hdr_h);
        dof_full_extent = vk::Extent2D{hdr_w, hdr_h};
    }
    return true;
}

vk::Pipeline NativePostFx::GetOrCreateTonemapPipeline(vk::Format color_format) {
    if (auto it = tonemap_pipelines.find(color_format); it != tonemap_pipelines.end()) {
        return *it->second;
    }

    const vk::Device device = instance.GetDevice();
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = *tonemap_vs,
            .pName = "main",
        },
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = *tonemap_fs,
            .pName = "main",
        },
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState write_all{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = 1,
        .pAttachments = &write_all,
    };
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = u32(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    auto pipe = Check<"create native postfx tonemap pipeline">(device.createGraphicsPipelineUnique(
        {}, vk::GraphicsPipelineCreateInfo{
                .pNext = &rendering,
                .stageCount = u32(stages.size()),
                .pStages = stages.data(),
                .pVertexInputState = &vertex_input,
                .pInputAssemblyState = &assembly,
                .pViewportState = &viewport,
                .pRasterizationState = &raster,
                .pMultisampleState = &multisample,
                .pColorBlendState = &blend,
                .pDynamicState = &dynamic,
                .layout = *tonemap_layout,
            }));
    const vk::Pipeline handle = *pipe;
    tonemap_pipelines.emplace(color_format, std::move(pipe));
    return handle;
}

vk::Pipeline NativePostFx::GetOrCreateTonemapFusedPipeline(vk::Format color_format) {
    if (auto it = tonemap_fused_pipelines.find(color_format);
        it != tonemap_fused_pipelines.end()) {
        return *it->second;
    }

    const vk::Device device = instance.GetDevice();
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = *tonemap_vs,
            .pName = "main",
        },
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = *tonemap_fused_fs,
            .pName = "main",
        },
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState write_all{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = 1,
        .pAttachments = &write_all,
    };
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = u32(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    auto pipe = Check<"create native postfx tonemap_fused pipeline">(
        device.createGraphicsPipelineUnique(
            {}, vk::GraphicsPipelineCreateInfo{
                    .pNext = &rendering,
                    .stageCount = u32(stages.size()),
                    .pStages = stages.data(),
                    .pVertexInputState = &vertex_input,
                    .pInputAssemblyState = &assembly,
                    .pViewportState = &viewport,
                    .pRasterizationState = &raster,
                    .pMultisampleState = &multisample,
                    .pColorBlendState = &blend,
                    .pDynamicState = &dynamic,
                    .layout = *tonemap_fused_layout,
                }));
    const vk::Pipeline handle = *pipe;
    tonemap_fused_pipelines.emplace(color_format, std::move(pipe));
    return handle;
}

bool NativePostFx::EnsureFireHazeTarget(u32 hdr_w, u32 hdr_h) {
    if (hdr_w < 64u || hdr_h < 64u) {
        return false;
    }
    if (ExtentMatches(fire_haze_hdr, hdr_w, hdr_h) && fire_haze_hdr_view) {
        return true;
    }
    scheduler.Finish();
    if (async_compute) {
        async_compute->WaitIdle(scheduler);
    }
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();
    const bool share_async = async_compute && async_compute->Available();
    const std::array<u32, 2> share_families{
        instance.GetGraphicsQueueFamilyIndex(),
        share_async ? async_compute->QueueFamilyIndex() : instance.GetGraphicsQueueFamilyIndex(),
    };
    fire_haze_hdr_view.reset();
    fire_haze_hdr = VideoCore::HostImage(device, allocator);
    fire_haze_hdr.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {hdr_w, hdr_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
        .sharingMode = share_async ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = share_async ? 2u : 0u,
        .pQueueFamilyIndices = share_async ? share_families.data() : nullptr,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    fire_haze_hdr_view = Check<"create fire haze hdr view">(device.createImageViewUnique({
        .image = vk::Image(fire_haze_hdr),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    fire_haze_extent = vk::Extent2D{hdr_w, hdr_h};
    return true;
}

bool NativePostFx::EnsureNativeHdrTargets(u32 out_w, u32 out_h) {
    if (out_w < 64u || out_h < 64u) {
        return false;
    }
    if (ExtentMatches(native_hdr_img, out_w, out_h) && native_hdr_view &&
        ExtentMatches(pre_hud_sdr_img, out_w, out_h) && pre_hud_sdr_view) {
        return true;
    }

    InvalidateNativeHdrOutput();
    scheduler.Finish();
    if (async_compute) {
        async_compute->WaitIdle(scheduler);
    }
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    native_hdr_view.reset();
    native_hdr_img = VideoCore::HostImage(device, allocator);
    native_hdr_img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {out_w, out_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    native_hdr_view = Check<"create native hdr view">(device.createImageViewUnique({
        .image = vk::Image(native_hdr_img),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    pre_hud_sdr_view.reset();
    pre_hud_sdr_img = VideoCore::HostImage(device, allocator);
    pre_hud_sdr_img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {out_w, out_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    pre_hud_sdr_view = Check<"create pre hud sdr view">(device.createImageViewUnique({
        .image = vk::Image(pre_hud_sdr_img),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    native_hdr_extent = vk::Extent2D{out_w, out_h};
    return true;
}

bool NativePostFx::EnsurePreHudCopyTarget(u32 out_w, u32 out_h, vk::Format unorm_fmt,
                                          bool swap_rb) {
    if (out_w < 64u || out_h < 64u) {
        return false;
    }
    if (ExtentMatches(pre_hud_copy_img, out_w, out_h) && pre_hud_copy_view &&
        pre_hud_copy_format == unorm_fmt && pre_hud_copy_swap_rb == swap_rb) {
        return true;
    }
    scheduler.Finish();
    if (async_compute) {
        async_compute->WaitIdle(scheduler);
    }
    const vk::Device device = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();
    pre_hud_copy_view.reset();
    pre_hud_copy_img = VideoCore::HostImage(device, allocator);
    pre_hud_copy_img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = unorm_fmt,
        .extent = {out_w, out_h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    const vk::ComponentMapping components =
        swap_rb ? vk::ComponentMapping{vk::ComponentSwizzle::eB, vk::ComponentSwizzle::eG,
                                       vk::ComponentSwizzle::eR, vk::ComponentSwizzle::eA}
                : vk::ComponentMapping{};
    pre_hud_copy_view = Check<"create pre hud copy view">(device.createImageViewUnique({
        .image = vk::Image(pre_hud_copy_img),
        .viewType = vk::ImageViewType::e2D,
        .format = unorm_fmt,
        .components = components,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    pre_hud_copy_format = unorm_fmt;
    pre_hud_copy_swap_rb = swap_rb;
    return true;
}

bool NativePostFx::GetPendingNativeHdr(vk::ImageView& out_view, vk::Extent2D& out_extent) {
    std::scoped_lock lock{native_hdr_mutex};
    if (!pending_native_hdr.valid || !pending_native_hdr.hdr_view) {
        return false;
    }
    out_view = pending_native_hdr.hdr_view;
    out_extent = pending_native_hdr.extent;
    return true;
}

void NativePostFx::SetPendingNativeHdrAaView(vk::ImageView aa_hdr_view, vk::Extent2D aa_extent) {
    if (!aa_hdr_view) {
        return;
    }
    std::scoped_lock lock{native_hdr_mutex};
    if (pending_native_hdr.valid) {
        pending_native_hdr.hdr_view = aa_hdr_view;
        pending_native_hdr.extent = aa_extent;
        pending_native_hdr.native_hdr_aa_applied = true;
        pending_native_hdr.pre_hud_post_processed = false;
    }
}

void NativePostFx::CapturePreHudSnapshot(vk::Image src_img, vk::ImageLayout src_layout, u32 width,
                                         u32 height, vk::Format src_format, bool post_aa_or_rcas) {
    if (!HasPendingNativeHdr() || !src_img || width < 64u || height < 64u) {
        return;
    }
    const vk::Format unorm_fmt =
        (src_format == vk::Format::eB8G8R8A8Unorm || src_format == vk::Format::eB8G8R8A8Srgb)
            ? vk::Format::eB8G8R8A8Unorm
            : vk::Format::eR8G8B8A8Unorm;
    // Bloodborne's guest LDR target uses R8G8B8A8Unorm storage with BGRA channel order
    // (`bgra_export == true`). Swizzle `pre_hud_copy_view` back to canonical RGB so
    // `present_encode.frag`'s pixelwise HUD diff matches `source` bit-for-bit across FXAA/SMAA
    // and upscaled paths (refs #91).
    bool swap_rb = false;
    {
        std::scoped_lock lock{native_hdr_mutex};
        if (!pending_native_hdr.valid) {
            return;
        }
        swap_rb = pending_native_hdr.bgra_export && (unorm_fmt == vk::Format::eR8G8B8A8Unorm);
    }
    if (!EnsurePreHudCopyTarget(width, height, unorm_fmt, swap_rb)) {
        return;
    }
    const vk::Image dst_img = vk::Image(pre_hud_copy_img);
    const vk::ImageCopy region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .extent = {width, height, 1},
    };
    scheduler.Record([src_img, src_layout, dst_img, region](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const bool need_src_transit = (src_layout != vk::ImageLayout::eTransferSrcOptimal);
        std::array<vk::ImageMemoryBarrier2, 2> pre{};
        u32 pre_count = 0u;
        pre[pre_count++] = vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = dst_img,
            .subresourceRange = one_range,
        };
        if (need_src_transit) {
            pre[pre_count++] = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = src_layout,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = src_img,
                .subresourceRange = one_range,
            };
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = pre_count,
                                 .pImageMemoryBarriers = pre.data()});
        cmdbuf.copyImage(src_img, vk::ImageLayout::eTransferSrcOptimal, dst_img,
                         vk::ImageLayout::eTransferDstOptimal, region);
        std::array<vk::ImageMemoryBarrier2, 2> post{};
        u32 post_count = 0u;
        post[post_count++] = vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = dst_img,
            .subresourceRange = one_range,
        };
        if (need_src_transit) {
            post[post_count++] = vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = src_layout,
                .image = src_img,
                .subresourceRange = one_range,
            };
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = post_count,
                                 .pImageMemoryBarriers = post.data()});
    });
    std::scoped_lock lock{native_hdr_mutex};
    if (pending_native_hdr.valid) {
        pending_native_hdr.pre_hud_view = *pre_hud_copy_view;
        pending_native_hdr.pre_hud_extent = vk::Extent2D{width, height};
        if (!pending_native_hdr.native_hdr_aa_applied) {
            pending_native_hdr.pre_hud_post_processed =
                pending_native_hdr.pre_hud_post_processed || post_aa_or_rcas;
        }
    }
}

vk::Pipeline NativePostFx::GetOrCreateTonemapHdrPipeline(vk::Format color_format) {
    if (auto it = tonemap_hdr_pipelines.find(color_format); it != tonemap_hdr_pipelines.end()) {
        return *it->second;
    }

    const vk::Device device = instance.GetDevice();
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = *tonemap_vs,
            .pName = "main",
        },
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = *tonemap_hdr_fs,
            .pName = "main",
        },
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState write_all{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const std::array<vk::PipelineColorBlendAttachmentState, 3> blend_atts{
        write_all,
        write_all,
        write_all,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = u32(blend_atts.size()),
        .pAttachments = blend_atts.data(),
    };
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = u32(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    const std::array<vk::Format, 3> formats{
        color_format,
        vk::Format::eR16G16B16A16Sfloat,
        vk::Format::eR8G8B8A8Unorm,
    };
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = u32(formats.size()),
        .pColorAttachmentFormats = formats.data(),
    };
    auto pipe = Check<"create native postfx tonemap_hdr pipeline">(
        device.createGraphicsPipelineUnique(
            {}, vk::GraphicsPipelineCreateInfo{
                    .pNext = &rendering,
                    .stageCount = u32(stages.size()),
                    .pStages = stages.data(),
                    .pVertexInputState = &vertex_input,
                    .pInputAssemblyState = &assembly,
                    .pViewportState = &viewport,
                    .pRasterizationState = &raster,
                    .pMultisampleState = &multisample,
                    .pColorBlendState = &blend,
                    .pDynamicState = &dynamic,
                    .layout = *tonemap_layout,
                }));
    const vk::Pipeline handle = *pipe;
    tonemap_hdr_pipelines.emplace(color_format, std::move(pipe));
    return handle;
}

vk::Pipeline NativePostFx::GetOrCreateTonemapFusedHdrPipeline(vk::Format color_format) {
    if (auto it = tonemap_fused_hdr_pipelines.find(color_format);
        it != tonemap_fused_hdr_pipelines.end()) {
        return *it->second;
    }

    const vk::Device device = instance.GetDevice();
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = *tonemap_vs,
            .pName = "main",
        },
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = *tonemap_fused_hdr_fs,
            .pName = "main",
        },
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{.lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState write_all{
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const std::array<vk::PipelineColorBlendAttachmentState, 3> blend_atts{
        write_all,
        write_all,
        write_all,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = u32(blend_atts.size()),
        .pAttachments = blend_atts.data(),
    };
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = u32(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    const std::array<vk::Format, 3> formats{
        color_format,
        vk::Format::eR16G16B16A16Sfloat,
        vk::Format::eR8G8B8A8Unorm,
    };
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = u32(formats.size()),
        .pColorAttachmentFormats = formats.data(),
    };
    auto pipe = Check<"create native postfx tonemap_fused_hdr pipeline">(
        device.createGraphicsPipelineUnique(
            {}, vk::GraphicsPipelineCreateInfo{
                    .pNext = &rendering,
                    .stageCount = u32(stages.size()),
                    .pStages = stages.data(),
                    .pVertexInputState = &vertex_input,
                    .pInputAssemblyState = &assembly,
                    .pViewportState = &viewport,
                    .pRasterizationState = &raster,
                    .pMultisampleState = &multisample,
                    .pColorBlendState = &blend,
                    .pDynamicState = &dynamic,
                    .layout = *tonemap_fused_layout,
                }));
    const vk::Pipeline handle = *pipe;
    tonemap_fused_hdr_pipelines.emplace(color_format, std::move(pipe));
    return handle;
}

bool NativePostFx::Execute(const BbCp::DirectVk::NativePostProcessArgs& args,
                           TemporalUpscaler* upscaler, VideoCore::ImageId live_scene_depth_id,
                           u64 live_scene_depth_uid, const CameraMotion* camera_motion,
                           u8 pass2e_fps_q4, VkVolumetricFog* volumetric_fog,
                           VkRtAccelManager* rt_accel, VkRtShadowsPass* rt_shadows,
                           VkRtReflectionsPass* rt_reflections, VkRtGiPass* rt_gi,
                           VkRtEmissivePool* rt_emissive_pool,
                           VkRtRestirDiPass* rt_restir_di,
                           VkRtRadianceHashGrid* rt_hash_grid,
                           VkPathTracerPass* rt_path_tracer) {
    if (!EnsureInit()) {
        return false;
    }

    // 1. Resolve HDR input scene texture from T#.
    Gcn::Image hdr_sharp{};
    std::memcpy(&hdr_sharp, args.in_color_tsharp, sizeof(hdr_sharp));
    u8 hdr_gen8 = 0u;
    (void)VideoCore::DirectTextures::UnpackAndCleanSrv(hdr_sharp, hdr_gen8);
    if (!hdr_sharp.Valid()) {
        return false;
    }
    Shader::ImageResource hdr_res{};
    hdr_res.is_written = false;
    hdr_res.needs_native = false;
    VideoCore::TextureCache::ImageDesc hdr_desc{hdr_sharp, hdr_res};
    const VideoCore::ImageId hdr_id = texture_cache.FindImage(hdr_desc);
    if (!hdr_id) {
        return false;
    }
    const auto& hdr_view_obj = texture_cache.FindTexture(hdr_id, hdr_desc);
    auto& hdr_image = texture_cache.GetImage(hdr_id);

    // 2. Resolve destination LDR render target from Gcn::ColorBuffer (11 dwords).
    Gcn::ColorBuffer col_buf{};
    std::memcpy(&col_buf, args.out_cb_regs, sizeof(args.out_cb_regs));
    if (!col_buf) {
        return false;
    }
    const Gcn::CbDbExtent hint = std::bit_cast<Gcn::CbDbExtent>(args.out_cb_regs[6]);
    VideoCore::TextureCache::ImageDesc out_desc{col_buf, hint};
    const VideoCore::ImageId out_id = texture_cache.FindImage(out_desc);
    if (!out_id) {
        return false;
    }
    const auto& out_view_obj = texture_cache.FindRenderTarget(out_id, out_desc);
    auto& out_image = texture_cache.GetImage(out_id);

    // 3. Optionally resolve biome 16x16x16 3D LUT texture from T#.
    bool lut3d_active = false;
    VideoCore::ImageId lut_id{};
    vk::ImageView lut_view = *dummy_lut3d_view;
    if ((args.flags & BbCp::DirectVk::kNativePostFlagLut3d) != 0u) {
        Gcn::Image lut_sharp{};
        std::memcpy(&lut_sharp, args.lut3d_tsharp, sizeof(lut_sharp));
        u8 lut_gen8 = 0u;
        (void)VideoCore::DirectTextures::UnpackAndCleanSrv(lut_sharp, lut_gen8);
        if (lut_sharp.Valid()) {
            Shader::ImageResource lut_res{};
            lut_res.is_written = false;
            lut_res.needs_native = false;
            VideoCore::TextureCache::ImageDesc lut_desc{lut_sharp, lut_res};
            lut_id = texture_cache.FindImage(lut_desc);
            if (lut_id) {
                const auto& lut_view_obj = texture_cache.FindTexture(lut_id, lut_desc);
                if (lut_view_obj.info.type == Gcn::ImageType::Color3D) {
                    lut_view = *lut_view_obj.image_view;
                    lut3d_active = true;
                }
            }
        }
    }

    const vk::Extent2D out_extent{
        out_image.info.size.width,
        out_image.info.size.height,
    };
    const vk::Extent2D hdr_extent{
        hdr_image.info.size.width,
        hdr_image.info.size.height,
    };
    if (out_extent.width == 0u || out_extent.height == 0u || hdr_extent.width == 0u ||
        hdr_extent.height == 0u) {
        return false;
    }

    const vk::Pipeline tonemap_pipe = GetOrCreateTonemapPipeline(out_image.info.pixel_format);
    if (!tonemap_pipe) {
        return false;
    }

    // 4. Close any active guest dynamic render pass & resolve Linear HDR Pre-Post AA/Upscaling.
    scheduler.EndRendering();

    const auto& settings = BbSettings::Get();
    const u32 dbg_npfx_mask = settings.dbg_npfx_disable_mask.load(std::memory_order_relaxed);
    if (dbg_npfx_mask & (1u << 4)) {
        lut3d_active = false;
        lut_view = *dummy_lut3d_view;
    }
    const bool auto_exp_on =
        ((args.flags & BbCp::DirectVk::kNativePostFlagAutoExposure) != 0u) &&
        ((dbg_npfx_mask & (1u << 3)) == 0u);
    const float ca_int_scale =
        std::clamp(settings.native_ca_intensity.load(std::memory_order_relaxed), 0.0f, 2.00f);
    const float ca_falloff =
        std::clamp(settings.native_ca_falloff.load(std::memory_order_relaxed), 0.0f, 1.00f);
    const bool ca_classic_mode =
        settings.native_ca_mode.load(std::memory_order_relaxed) == 0;
    const bool user_ca_wanted =
        settings.effects[0].load(std::memory_order_relaxed) && (ca_int_scale > 1e-4f);
    const bool scene_has_depth = (args.flags & BbCp::DirectVk::kNativePostFlagHasDepth) != 0u;
    // Keep user-enabled CA continuous across 3D sub-zones whose collision ToneMapId (e.g.
    // Iosefka's Clinic ToneMapId=100 in Blood Moon m24_01_0002 or empty *_0100 GPARAMs)
    // misses its map entry and falls back to default.gparam (CA Enable=0, Lat=0.0).
    const bool ca_on =
        (((dbg_npfx_mask & (1u << 7)) == 0u) &&
         ((((args.flags & BbCp::DirectVk::kNativePostFlagCa) != 0u) && (ca_int_scale > 1e-4f)) ||
          (user_ca_wanted && scene_has_depth)));
    const bool true_black_on =
        ((args.flags & BbCp::DirectVk::kNativePostFlagTrueBlack) != 0u) &&
        ((dbg_npfx_mask & (1u << 8)) == 0u);
    const bool reset_history = (args.flags & BbCp::DirectVk::kNativePostFlagResetHistory) != 0u;
    const bool bloom_flag_on =
        ((dbg_npfx_mask & (1u << 0)) == 0u) &&
        ((args.flags & BbCp::DirectVk::kNativePostFlagBloom) != 0u) &&
        (args.bloom_luminance > 1e-4f) &&
        (settings.native_bloom_intensity.load(std::memory_order_relaxed) > 1e-4f);

    // Step 3 & 4: Resolve Depth & Object Velocity (velWrap) when Motion Blur or DoF is enabled.
    const int mb_cam_lvl = std::clamp(settings.motion_blur_camera.load(std::memory_order_relaxed), 0, 3);
    const int mb_obj_lvl = std::clamp(settings.motion_blur_object.load(std::memory_order_relaxed), 0, 3);
    const bool mb_debug_vis = settings.native_mb_debug_vis.load(std::memory_order_relaxed);
    const bool mb_gparam_on = (args.flags & BbCp::DirectVk::kNativePostFlagMotionBlur) != 0u;
    const bool mb_wanted =
        ((dbg_npfx_mask & (1u << 2)) == 0u) &&
        ((mb_gparam_on && (mb_cam_lvl > 0 || mb_obj_lvl > 0)) || mb_debug_vis);
    const bool dof_wanted =
        ((dbg_npfx_mask & (1u << 1)) == 0u) &&
        ((args.flags & BbCp::DirectVk::kNativePostFlagDof) != 0u) && !mb_debug_vis;

    const bool volfog_apply_pending = volumetric_fog && volumetric_fog->HasPendingApply();
    bool has_depth = false;
    VideoCore::ImageId depth_id{};
    vk::ImageView depth_view = *dummy_black_2d_view;
    if ((mb_wanted || dof_wanted || volfog_apply_pending) &&
        (args.flags & BbCp::DirectVk::kNativePostFlagHasDepth) != 0u) {
        Gcn::Image depth_sharp{};
        std::memcpy(&depth_sharp, args.in_depth_tsharp, sizeof(depth_sharp));
        u8 depth_gen8 = 0u;
        (void)VideoCore::DirectTextures::UnpackAndCleanSrv(depth_sharp, depth_gen8);
        if (depth_sharp.Valid()) {
            Shader::ImageResource depth_res{};
            depth_res.is_written = false;
            depth_res.needs_native = false;
            VideoCore::TextureCache::ImageDesc depth_desc{depth_sharp, depth_res};
            depth_id = texture_cache.FindImage(depth_desc);
            if (depth_id) {
                const auto& depth_view_obj = texture_cache.FindTexture(depth_id, depth_desc);
                depth_view = *depth_view_obj.image_view;
                has_depth = true;
            }
        }
    }

    // Rom's Moonside Lake (`m32_00_00_00`, Y < -120 m) has zero opaque seabed below the water
    // plane: FromSoftware copies `Z_main` -> `viewBytes + 0xf48` at Pass 0x07 (eboot.bin 0x22a2811)
    // BEFORE Water Pass 0x1b/0x1c (`GXFlver_WaterBumpTriInteraction_FwdSdw.ppo`, depth_write=1)
    // writes exact 3D water depth into `Z_main`, leaving 3000 m skybox depth in `+0xf48`.
    // Reading live `Z_main` directly on Moonside Lake gives DoF and Camera Motion Blur exact 3D
    // water depth at zero extra copy cost while leaving all other maps 100% untouched.
    if (has_depth && depth_id && live_scene_depth_id && BbGuestHooks::InMoonsideLake()) {
        static const bool moonside_live_depth_enabled = [] {
            const char* env = std::getenv("BB_MOONSIDE_WATER_DEPTH");
            return !(env && env[0] == '0' && env[1] == '\0');
        }();
        if (moonside_live_depth_enabled) {
            const auto& orig_depth = texture_cache.GetImageUntouched(depth_id);
            auto* live_depth =
                texture_cache.TryGetImage(live_scene_depth_id, live_scene_depth_uid);
            if (live_depth && live_depth->info.props.is_depth &&
                (live_depth->usage_flags & vk::ImageUsageFlagBits::eSampled) &&
                live_depth->info.num_samples == 1u &&
                live_depth->info.size.width == orig_depth.info.size.width &&
                live_depth->info.size.height == orig_depth.info.size.height) {
                const vk::Image handle = live_depth->GetImage();
                const vk::Format fmt = live_depth->info.pixel_format;
                if (!live_depth_view || live_depth_view_img != handle ||
                    live_depth_view_uid != live_depth->image_uid || live_depth_view_fmt != fmt) {
                    if (live_depth_view) {
                        const vk::Device dev = instance.GetDevice();
                        const vk::ImageView old_view = live_depth_view.release();
                        scheduler.DeferOperation(
                            [dev, old_view] { dev.destroyImageView(old_view); });
                    }
                    live_depth_view = Check<"create moonside live depth view">(
                        instance.GetDevice().createImageViewUnique({
                            .image = handle,
                            .viewType = vk::ImageViewType::e2D,
                            .format = fmt,
                            .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1},
                        }));
                    live_depth_view_img = handle;
                    live_depth_view_uid = live_depth->image_uid;
                    live_depth_view_fmt = fmt;
                }
                depth_id = live_scene_depth_id;
                depth_view = *live_depth_view;
            }
        }
    }

    const bool wants_prepost_hdr =
        upscaler && upscaler->WantsPrePostHdr() &&
        (hdr_image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat);
    const bool fg_wanted_now = upscaler && upscaler->FrameGenWanted();
    const int aa_mode_now = settings.aa_mode.load(std::memory_order_relaxed);
    const bool upscaler_off_now =
        (settings.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff);
    const bool smaa_t2x_wanted =
        !wants_prepost_hdr &&
        ((upscaler && upscaler->SmaaT2xWanted()) ||
         (upscaler_off_now && aa_mode_now == BbSettings::AaSmaaT2x));
    const bool post_ldr_aa_wanted =
        !wants_prepost_hdr &&
        ((upscaler && upscaler->PostLdrAaActive()) ||
         (upscaler_off_now &&
          (aa_mode_now == BbSettings::AaFxaa || aa_mode_now == BbSettings::AaSmaa ||
           aa_mode_now == BbSettings::AaSmaaT2x)));
    const bool obj_moved = (args.flags & BbCp::DirectVk::kNativePostFlagObjMoved) != 0u;
    bool has_vel = false;
    VideoCore::ImageId vel_id{};
    VideoCore::ImageViewInfo vel_view_info{};
    vk::ImageView vel_view = *dummy_black_2d_view;
    u32 vel_fmt_dbg = 0u;
    u32 vel_w_dbg = 0u;
    u32 vel_h_dbg = 0u;
    if ((mb_wanted || wants_prepost_hdr || fg_wanted_now || smaa_t2x_wanted) &&
        (args.flags & BbCp::DirectVk::kNativePostFlagHasVel) != 0u) {
        Gcn::Image vel_sharp{};
        std::memcpy(&vel_sharp, args.vel_tsharp, sizeof(vel_sharp));
        u8 vel_gen8 = 0u;
        (void)VideoCore::DirectTextures::UnpackAndCleanSrv(vel_sharp, vel_gen8);
        if (vel_sharp.Valid()) {
            Shader::ImageResource vel_res{};
            vel_res.is_written = false;
            vel_res.needs_native = false;
            VideoCore::TextureCache::ImageDesc vel_desc{vel_sharp, vel_res};
            vel_id = texture_cache.FindImage(vel_desc);
            if (vel_id) {
                const auto& vel_img_dbg = texture_cache.GetImage(vel_id);
                vel_fmt_dbg = u32(vel_img_dbg.info.pixel_format);
                vel_w_dbg = vel_img_dbg.info.size.width;
                vel_h_dbg = vel_img_dbg.info.size.height;
                const auto& vel_view_obj = texture_cache.FindTexture(vel_id, vel_desc);
                vel_view = *vel_view_obj.image_view;
                vel_view_info = vel_desc.view_info;
                has_vel = true;
            }
        }
    }

    // Phase 1 (v1.2.4): Linear HDR temporal AA / upscaling (DLAA/DLSS/FSR 3.1/FSR 4/TAA).
    // - Case A (render == output, e.g. DLAA/NativeAA/TAA): runs FIRST on raw Linear HDR before
    //   MotionBlur, DoF, Bloom, Fire Heat Haze, Tonemap & CA -> zero conflict between AA & PostFX.
    // - Case B (render < output, e.g. DLSS/FSR Quality): MotionBlur & DoF run at render-res with
    //   pixel-exact depth/vel, then upscaler reconstructs output-res Linear HDR before Bloom/Tonemap/CA.
    vk::Image src_hdr_img = hdr_image.GetImage();
    vk::ImageView src_hdr_view = *hdr_view_obj.image_view;
    vk::ImageLayout src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageUsageFlags src_hdr_usage = hdr_image.usage_flags;
    vk::Extent2D render_extent = hdr_extent;
    vk::Extent2D post_aa_extent = hdr_extent;
    vk::Extent2D final_out_extent = out_extent;
    vk::ImageLayout depth_read_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    bool reduced_proxy = false;
    bool use_reduced_out_proxy = false;
    const bool resolve_reduced_postfx =
        !wants_prepost_hdr && upscaler && upscaler->IsReducedSceneTarget(hdr_image) &&
        upscaler->IsReducedSceneTarget(out_image);
    if (wants_prepost_hdr || resolve_reduced_postfx) {
        const auto prepost_in =
            upscaler->ResolvePrePostInput(hdr_id, src_hdr_view, depth_id, depth_view);
        if (prepost_in.color_image && prepost_in.color_view && prepost_in.render_extent.width > 0u &&
            prepost_in.render_extent.height > 0u &&
            (wants_prepost_hdr || prepost_in.reduced_proxy)) {
            src_hdr_img = prepost_in.color_image;
            src_hdr_view = prepost_in.color_view;
            src_hdr_layout = prepost_in.color_layout;
            src_hdr_usage = prepost_in.color_usage;
            render_extent = prepost_in.render_extent;
            if (wants_prepost_hdr) {
                post_aa_extent = prepost_in.output_extent;
                final_out_extent = prepost_in.output_extent;
            } else {
                post_aa_extent = prepost_in.render_extent;
                final_out_extent = prepost_in.render_extent;
                use_reduced_out_proxy = true;
            }
            reduced_proxy = prepost_in.reduced_proxy;
            if (reduced_proxy && prepost_in.depth_view) {
                depth_view = prepost_in.depth_view;
                depth_read_layout = prepost_in.depth_layout;
            }
        }
    }

    // Unified AAA pipeline order (NVIDIA DLSS / AMD FSR Programming Guide):
    // ALWAYS run temporal AA / upscaling (DLAA/DLSS/FSR 3.1/FSR 4/TAA) FIRST on raw, sharp,
    // jittered Linear HDR BEFORE MotionBlur, DoF, Bloom, Heat Haze, Tonemap & CA.
    // Running DoF before DLSS feeds stochastic IGN bokeh noise into the upscaler and ruins
    // fine foliage reconstruction at low input resolutions (e.g. DLSS 4.5 Ultra Performance).
    const int fps_q4_int_now = [&]() noexcept -> int {
        if (pass2e_fps_q4 >= 16u) {
            return static_cast<int>(pass2e_fps_q4);
        }
        const float frames30_now = std::clamp(BbFrameRate::CurrentFramesPer30(), 0.05f, 1.5f);
        const float fps_scale_now = std::clamp(1.0f / frames30_now, 1.0f, 12.0f);
        return std::clamp(static_cast<int>(std::lround(fps_scale_now * 16.0f)), 16, 255);
    }();
    bool vel_transited_early = false;
    if (upscaler && has_vel && vel_id && obj_moved &&
        (wants_prepost_hdr || fg_wanted_now || smaa_t2x_wanted)) {
        auto& vel_image = texture_cache.GetImage(vel_id);
        bool used_vel_proxy = false;
        if (reduced_proxy && runtime.scene_targets &&
            runtime.scene_targets->ProxyCurrent(vel_image, 0u)) {
            if (const auto vp = runtime.scene_targets->SampleProxy(vel_image, vel_view_info)) {
                vel_view = vp->view;
                used_vel_proxy = true;
                vel_transited_early = true;
                upscaler->SetNativeObjectVelocity(vel_view, vp->layout, u32(fps_q4_int_now));
            }
        }
        if (!used_vel_proxy) {
            runtime.Transit(&vel_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
            runtime.FlushBarriers();
            vel_transited_early = true;
            upscaler->SetNativeObjectVelocity(vel_view, vk::ImageLayout::eShaderReadOnlyOptimal,
                                              u32(fps_q4_int_now));
        }
    }

    // Stage 1.5 (v1.3.9-beta): Post-Skybox / Pre-Upscaler Deferred Volumetric Fog HDR composite.
    // Runs AFTER Bloodborne's Skybox (`depth == 1.0`, blend OFF), Moon, Water & forward passes so
    // sky pixels and distant cathedral spires receive 100% continuous volumetric fog/god rays, and
    // BEFORE DLSS/FSR/XeSS, FireHeatHaze, DoF, Bloom, and Tonemap + 3D LUT.
    if (volfog_apply_pending) {
        if (has_depth && depth_view) {
            if (reduced_proxy) {
                (void)volumetric_fog->ApplyDeferred(hdr_image.info.pixel_format, src_hdr_view,
                                                    src_hdr_img, src_hdr_layout,
                                                    render_extent.width, render_extent.height,
                                                    depth_view, depth_read_layout);
            } else {
                if (depth_id) {
                    auto& depth_image = texture_cache.GetImage(depth_id);
                    runtime.Transit(&depth_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                    vk::AccessFlagBits2::eShaderSampledRead);
                }
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentRead |
                                    vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view = *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                (void)volumetric_fog->ApplyDeferred(
                    hdr_image.info.pixel_format, hdr_rt_view, VK_NULL_HANDLE,
                    vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                    render_extent.height, depth_view, vk::ImageLayout::eShaderReadOnlyOptimal);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        } else {
            volumetric_fog->ClearPendingApply();
        }
    }

    // Stage 2 (v1.3.9-beta): Hardware RT Acceleration Structures & BVH Debug View.
    // Strictly 0.00 ms / 0 B VRAM when Off. When an RT BVH Debug mode is active in
    // `Insert -> Developer Debug`, builds/compacts Static BLAS, refits Dynamic Skinned BLAS,
    // builds 360-degree TLAS, and composites `rt_bvh_debug.comp` cleanly onto `src_hdr_view`
    // (100% compatible with DLSS/FSR/XeSS proxy-res and 16-bit HDR10).
    if (rt_shadows) {
        rt_shadows->ProcessFrameMaintenance();
    }
    if (rt_reflections) {
        rt_reflections->ProcessFrameMaintenance();
        // Stage 3B Iter 3: Capture quarter-res pure-sky HDR (`#233` Moon, Blood Moon & night clouds)
        // strictly BEFORE DebugBlit / Upscaler / Bloom / Tonemap so next-frame SkyMiss rays reflect
        // the real blazing Moon with zero blood VFX or foreground bleed (~0.01 ms, 1.15 MiB).
        if (rt_reflections->ExecutedThisFrame()) {
            if (!reduced_proxy) {
                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
            rt_reflections->CapturePostSkyboxSky(src_hdr_view, src_hdr_layout, render_extent.width,
                                                 render_extent.height);
        }
    }
    if (rt_accel && rt_accel->IsHardwareSupported()) {
        rt_accel->ProcessFrameMaintenance();
        const int rt_dbg_mode = BbSettings::EffectiveRtBvhDebugMode();
        const int rt_sh_dbg = (BbSettings::EffectiveRtShadowsMode() > 0)
                                  ? BbSettings::EffectiveRtShadowsDebugMode()
                                  : 0;
        const int rtao_dbg =
            BbSettings::EffectiveRtaoEnabled() ? BbSettings::EffectiveRtaoDebugMode() : 0;
        const int rt_refl_dbg = (BbSettings::EffectiveRtReflectionsMode() > 0)
                                    ? BbSettings::EffectiveRtReflectionsDebugMode()
                                    : 0;
        const int rt_gi_dbg =
            (BbSettings::EffectiveRtGiMode() > 0) ? BbSettings::EffectiveRtGiDebugMode() : 0;
        const int rt_restir_dbg =
            (BbSettings::EffectiveRtRestirDiMode() > 0) ? BbSettings::EffectiveRtRestirDiDebugMode()
                                                        : 0;
        const int rt_pt_dbg =
            (BbSettings::EffectiveRtPathTracerMode() > 0)
                ? BbSettings::EffectiveRtPathTracerDebugMode()
                : 0;
        const vk::ImageView dbg_depth_v = has_depth ? depth_view : VK_NULL_HANDLE;
        const vk::ImageLayout dbg_depth_l = depth_read_layout;
        bool xray_rendered = false;

        if (rt_emissive_pool) {
            rt_emissive_pool->ProcessFrameMaintenance();
            if (rt_emissive_pool->IsActiveThisFrame() && !rt_emissive_pool->BuiltThisFrame() &&
                camera_motion) {
                const auto cam = camera_motion->SnapshotForSsr();
                if (cam.valid && rt_accel->BuildFrame(cam)) {
                    (void)rt_emissive_pool->BuildFrame(cam);
                }
            }
        }
        if (rt_dbg_mode > 0 && camera_motion) {
            const auto cam = camera_motion->SnapshotForSsr();
            if (cam.valid && rt_accel->BuildFrame(cam)) {
                vk::Buffer em_hdr_buf = VK_NULL_HANDLE;
                vk::Buffer em_lights_buf = VK_NULL_HANDLE;
                if (rt_emissive_pool && rt_emissive_pool->IsActiveThisFrame() &&
                    rt_emissive_pool->BuildFrame(cam)) {
                    em_hdr_buf = rt_emissive_pool->ActiveHeaderBuffer();
                    em_lights_buf = rt_emissive_pool->ActiveLightsBuffer();
                }
                vk::Buffer hg_keys_buf = VK_NULL_HANDLE;
                vk::Buffer hg_res_buf = VK_NULL_HANDLE;
                if (rt_dbg_mode == 7 && rt_hash_grid && rt_hash_grid->ExecutedThisFrame()) {
                    hg_keys_buf = rt_hash_grid->ActiveKeysBuffer();
                    hg_res_buf = rt_hash_grid->ActiveResolvedBuffer();
                }
                if (reduced_proxy) {
                    xray_rendered = rt_accel->ExecuteDebugView(
                        static_cast<u32>(rt_dbg_mode), cam, hdr_image.info.pixel_format,
                        src_hdr_view, src_hdr_img, src_hdr_layout, render_extent.width,
                        render_extent.height, em_hdr_buf, em_lights_buf, hg_keys_buf, hg_res_buf);
                } else {
                    runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                    vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                    vk::AccessFlagBits2::eColorAttachmentWrite);
                    runtime.FlushBarriers();

                    VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                    rt_desc.view_info.mapping = vk::ComponentMapping{};
                    const vk::ImageView hdr_rt_view =
                        *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                    xray_rendered = rt_accel->ExecuteDebugView(
                        static_cast<u32>(rt_dbg_mode), cam, hdr_image.info.pixel_format,
                        hdr_rt_view, VK_NULL_HANDLE, vk::ImageLayout::eColorAttachmentOptimal,
                        render_extent.width, render_extent.height, em_hdr_buf, em_lights_buf,
                        hg_keys_buf, hg_res_buf);

                    runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                    vk::PipelineStageFlagBits2::eComputeShader |
                                        vk::PipelineStageFlagBits2::eFragmentShader,
                                    vk::AccessFlagBits2::eShaderRead);
                    runtime.FlushBarriers();
                    src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
                }
                if (xray_rendered && rt_emissive_pool && em_hdr_buf) {
                    rt_emissive_pool->NoteConsumerSubmitTick(scheduler.CurrentTick());
                }
                if (xray_rendered && rt_hash_grid && hg_keys_buf) {
                    rt_hash_grid->NoteConsumerSubmitTick(scheduler.CurrentTick());
                }
            }
        } else if (rt_pt_dbg >= 2 && rt_path_tracer && rt_path_tracer->ExecutedThisFrame()) {
            const float pt_int = BbSettings::EffectiveRtPathTracerIntensity();
            if (reduced_proxy) {
                xray_rendered = rt_path_tracer->ExecuteDebugBlit(
                    rt_pt_dbg, pt_int, hdr_image.info.pixel_format, src_hdr_view, src_hdr_img,
                    src_hdr_layout, render_extent.width, render_extent.height, dbg_depth_v,
                    dbg_depth_l);
            } else {
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view =
                    *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                xray_rendered = rt_path_tracer->ExecuteDebugBlit(
                    rt_pt_dbg, pt_int, hdr_image.info.pixel_format, hdr_rt_view, VK_NULL_HANDLE,
                    vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                    render_extent.height, dbg_depth_v, dbg_depth_l);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        } else if (rt_restir_dbg == 2 && rt_restir_di && rt_restir_di->ExecutedThisFrame()) {
            const float rdi_int = BbSettings::EffectiveRtRestirDiIntensity();
            if (reduced_proxy) {
                xray_rendered = rt_restir_di->ExecuteDebugBlit(
                    rdi_int, hdr_image.info.pixel_format, src_hdr_view, src_hdr_img, src_hdr_layout,
                    render_extent.width, render_extent.height, dbg_depth_v, dbg_depth_l);
            } else {
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view =
                    *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                xray_rendered = rt_restir_di->ExecuteDebugBlit(
                    rdi_int, hdr_image.info.pixel_format, hdr_rt_view, VK_NULL_HANDLE,
                    vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                    render_extent.height, dbg_depth_v, dbg_depth_l);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        } else if (rt_sh_dbg >= 3 && rt_shadows) {
            const vk::ImageView dbg_src = (rt_sh_dbg == 3) ? rt_shadows->MoonVisView()
                                                           : rt_shadows->LocalVisView();
            const u32 ch_mode = 1u;
            if (dbg_src) {
                if (reduced_proxy) {
                    xray_rendered = rt_accel->ExecuteExternalDebugBlit(
                        dbg_src, ch_mode, hdr_image.info.pixel_format, src_hdr_view, src_hdr_img,
                        src_hdr_layout, render_extent.width, render_extent.height);
                } else {
                    runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                    vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                    vk::AccessFlagBits2::eColorAttachmentWrite);
                    runtime.FlushBarriers();

                    VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                    rt_desc.view_info.mapping = vk::ComponentMapping{};
                    const vk::ImageView hdr_rt_view =
                        *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                    xray_rendered = rt_accel->ExecuteExternalDebugBlit(
                        dbg_src, ch_mode, hdr_image.info.pixel_format, hdr_rt_view, VK_NULL_HANDLE,
                        vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                        render_extent.height);

                    runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                    vk::PipelineStageFlagBits2::eComputeShader |
                                        vk::PipelineStageFlagBits2::eFragmentShader,
                                    vk::AccessFlagBits2::eShaderRead);
                    runtime.FlushBarriers();
                    src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
                }
            }
        } else if (rtao_dbg == 3 && rt_gi && rt_gi->RtaoExecutedThisFrame()) {
            if (reduced_proxy) {
                xray_rendered = rt_gi->ExecuteRtaoDebugBlit(
                    hdr_image.info.pixel_format, src_hdr_view, src_hdr_img, src_hdr_layout,
                    render_extent.width, render_extent.height, dbg_depth_v, dbg_depth_l);
            } else {
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view =
                    *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                xray_rendered = rt_gi->ExecuteRtaoDebugBlit(
                    hdr_image.info.pixel_format, hdr_rt_view, VK_NULL_HANDLE,
                    vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                    render_extent.height, dbg_depth_v, dbg_depth_l);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        } else if (rt_refl_dbg >= 3 && rt_reflections && rt_reflections->ExecutedThisFrame()) {
            // Standardized UI indices (3 = Refl Only, 4 = Hit Dist & Mask) map to shader modes (2, 3).
            const u32 refl_shader_mode = static_cast<u32>(rt_refl_dbg - 1);
            if (reduced_proxy) {
                xray_rendered = rt_reflections->ExecuteDebugBlit(
                    refl_shader_mode, hdr_image.info.pixel_format, src_hdr_view, src_hdr_img,
                    src_hdr_layout, render_extent.width, render_extent.height);
            } else {
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view =
                    *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                xray_rendered = rt_reflections->ExecuteDebugBlit(
                    refl_shader_mode, hdr_image.info.pixel_format, hdr_rt_view, VK_NULL_HANDLE,
                    vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                    render_extent.height);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        } else if (rt_gi_dbg >= 3 && rt_gi && rt_gi->ExecutedThisFrame()) {
            const float gi_int = BbSettings::EffectiveRtGiIntensity();
            if (reduced_proxy) {
                xray_rendered = rt_gi->ExecuteDebugBlit(
                    static_cast<u32>(rt_gi_dbg), gi_int, hdr_image.info.pixel_format, src_hdr_view,
                    src_hdr_img, src_hdr_layout, render_extent.width, render_extent.height,
                    dbg_depth_v, dbg_depth_l);
            } else {
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view =
                    *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                xray_rendered = rt_gi->ExecuteDebugBlit(
                    static_cast<u32>(rt_gi_dbg), gi_int, hdr_image.info.pixel_format, hdr_rt_view,
                    VK_NULL_HANDLE, vk::ImageLayout::eColorAttachmentOptimal, render_extent.width,
                    render_extent.height, dbg_depth_v, dbg_depth_l);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        }

        // Zero-shader crisp 2px warm-gold vertical center Split divider (shared by all 4 RT Split views).
        const bool any_rt_split =
            !xray_rendered &&
            ((rt_sh_dbg == 2 && rt_shadows) ||
             (rtao_dbg == 2 && rt_gi && rt_gi->RtaoExecutedThisFrame()) ||
             (rt_refl_dbg == 2 && rt_reflections && rt_reflections->ExecutedThisFrame()) ||
             (rt_gi_dbg == 2 && rt_gi && rt_gi->ExecutedThisFrame()) ||
             (rt_restir_dbg == 1 && rt_restir_di && rt_restir_di->ExecutedThisFrame()) ||
             (rt_pt_dbg == 1 && rt_path_tracer && rt_path_tracer->ExecutedThisFrame()));
        if (any_rt_split && render_extent.width >= 4u && render_extent.height >= 4u) {
            const u32 rw = render_extent.width;
            const u32 rh = render_extent.height;
            const s32 line_x = static_cast<s32>(rw / 2u) - 1;
            auto draw_split_line = [&](vk::ImageView rt_view, vk::Image px_img,
                                       vk::ImageLayout px_restore) {
                scheduler.Record([rt_view, px_img, px_restore, rw, rh,
                                  line_x](vk::CommandBuffer cmd) {
                    const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u,
                                                        0u, 1u};
                    if (px_img && px_restore != vk::ImageLayout::eColorAttachmentOptimal) {
                        const vk::ImageMemoryBarrier2 to_att{
                            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead |
                                             vk::AccessFlagBits2::eMemoryWrite,
                            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                             vk::AccessFlagBits2::eColorAttachmentWrite,
                            .oldLayout = px_restore,
                            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                            .image = px_img,
                            .subresourceRange = rng,
                        };
                        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u,
                                              .pImageMemoryBarriers = &to_att});
                    }
                    const vk::RenderingAttachmentInfo ca{
                        .imageView = rt_view,
                        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                        .loadOp = vk::AttachmentLoadOp::eLoad,
                        .storeOp = vk::AttachmentStoreOp::eStore,
                    };
                    cmd.beginRendering({
                        .renderArea = {{0, 0}, {rw, rh}},
                        .layerCount = 1u,
                        .colorAttachmentCount = 1u,
                        .pColorAttachments = &ca,
                    });
                    const vk::ClearAttachment clr_att{
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .colorAttachment = 0u,
                        .clearValue =
                            vk::ClearColorValue{std::array<float, 4>{0.85f, 0.72f, 0.22f, 1.0f}},
                    };
                    const vk::ClearRect clr_rect{
                        .rect = {{line_x, 0}, {2u, rh}},
                        .baseArrayLayer = 0u,
                        .layerCount = 1u,
                    };
                    cmd.clearAttachments(1u, &clr_att, 1u, &clr_rect);
                    cmd.endRendering();
                    if (px_img && px_restore != vk::ImageLayout::eColorAttachmentOptimal) {
                        const vk::ImageMemoryBarrier2 restore{
                            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                            .newLayout = px_restore,
                            .image = px_img,
                            .subresourceRange = rng,
                        };
                        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u,
                                              .pImageMemoryBarriers = &restore});
                    }
                });
            };
            if (reduced_proxy) {
                draw_split_line(src_hdr_view, src_hdr_img, src_hdr_layout);
            } else {
                runtime.Transit(&hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentRead |
                                    vk::AccessFlagBits2::eColorAttachmentWrite);
                runtime.FlushBarriers();

                VideoCore::TextureCache::ImageDesc rt_desc = hdr_desc;
                rt_desc.view_info.mapping = vk::ComponentMapping{};
                const vk::ImageView hdr_rt_view =
                    *texture_cache.FindTexture(hdr_id, rt_desc).image_view;
                draw_split_line(hdr_rt_view, VK_NULL_HANDLE,
                                vk::ImageLayout::eColorAttachmentOptimal);

                runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eFragmentShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
        }
    }

    const std::array<float, 2> frame_depth_jitter =
        (upscaler && wants_prepost_hdr) ? upscaler->Jitter() : std::array<float, 2>{0.0f, 0.0f};
    TemporalUpscaler::PrePostHdrResult aa_res{};
    if (wants_prepost_hdr) {
        aa_res = upscaler->RunPrePostHdr(hdr_id, src_hdr_img, src_hdr_view, src_hdr_layout,
                                         render_extent, src_hdr_usage, /*src_is_guest_hdr=*/true,
                                         out_id, out_image.info.pixel_format, out_extent);
        if (aa_res.executed) {
            src_hdr_img = aa_res.image;
            src_hdr_view = aa_res.view;
            src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            render_extent = aa_res.extent;
            post_aa_extent = aa_res.extent;
            final_out_extent = aa_res.extent;
        } else {
            post_aa_extent = hdr_extent;
            final_out_extent = out_extent;
        }
    }

    // 3-in-1 Pass Fusion eligibility: fuse full-res MotionBlur + DoF Composite + CA into Tonemap
    // when render == output resolution, MB debug vis is off, and we are not combining active MB + CA
    // (to avoid invoking multi-tap EvalMotionBlur per CA wavelength tap on motion frames).
    // Eliminates full-res FP16 intermediates (59 MiB VRAM @ 1440p) and ~118 MiB/f bandwidth.
    const bool cam_moved = (args.flags & BbCp::DirectVk::kNativePostFlagCamMoved) != 0u;
    const bool mb_cam_active = mb_wanted && (mb_cam_lvl > 0) && has_depth && cam_moved;
    const bool mb_obj_active = mb_wanted && (mb_obj_lvl > 0) && has_vel && obj_moved;
    const bool mb_want_active = mb_cam_active || mb_obj_active || mb_debug_vis;
    const bool can_fuse_postfx = PostFxFusionEnabled() && ((dbg_npfx_mask & (1u << 5)) == 0u) &&
                                 !mb_debug_vis && !(ca_on && mb_want_active) &&
                                 render_extent.width == final_out_extent.width &&
                                 render_extent.height == final_out_extent.height;

    const bool mb_active = mb_want_active &&
                           EnsureMotionBlurTargets(render_extent.width, render_extent.height,
                                                   !can_fuse_postfx);
    // Pack #1 (#6 + #10): After >=2 consecutive static frames with neither camera nor object
    // motion, let Rasterizer skip the redundant 2-pass ps_abf92450 velocity dilation (which is
    // a mathematical no-op when v==0). Immediately cleared on any motion frame.
    {
        static u32 s_static_mb_streak = 0u;
        if (mb_wanted && !cam_moved && !obj_moved && !mb_debug_vis) {
            if (s_static_mb_streak < 2u) {
                ++s_static_mb_streak;
            }
            BbStats::mb_idle_skip_dilate.store(s_static_mb_streak >= 2u, std::memory_order_relaxed);
        } else {
            s_static_mb_streak = 0u;
            BbStats::mb_idle_skip_dilate.store(false, std::memory_order_relaxed);
        }
    }
    const bool rt_bvh_debug_on =
        (BbSettings::EffectiveRtBvhDebugMode() != 0) ||
        (BbSettings::EffectiveRtShadowsMode() > 0 && BbSettings::EffectiveRtShadowsDebugMode() != 0) ||
        (BbSettings::EffectiveRtaoEnabled() && BbSettings::EffectiveRtaoDebugMode() != 0) ||
        (BbSettings::EffectiveRtReflectionsMode() > 0 &&
         BbSettings::EffectiveRtReflectionsDebugMode() != 0) ||
        (BbSettings::EffectiveRtGiMode() > 0 && BbSettings::EffectiveRtGiDebugMode() != 0) ||
        (BbSettings::EffectiveRtRestirDiMode() > 0 &&
         BbSettings::EffectiveRtRestirDiDebugMode() != 0) ||
        (BbSettings::EffectiveRtPathTracerMode() > 0 &&
         BbSettings::EffectiveRtPathTracerDebugMode() != 0);
    const bool dof_active =
        !rt_bvh_debug_on && dof_wanted && has_depth &&
        EnsureDofTargets(render_extent.width, render_extent.height, !can_fuse_postfx);
    const bool bloom_on =
        bloom_flag_on && EnsureBloomPyramid(post_aa_extent.width, post_aa_extent.height);

    // Prepare 3D depth-guarded bonfire / world-fire thermal heat haze plumes (zero GPU work when
    // disabled or when no bonfires are currently visible on screen).
    struct alignas(16) FireHeatHazeUbo {
        float view_row[12];
        float inv_view_row[12];
        float proj[4];
        float screen_time[4];
        GpuFireHeatPlume plumes[FireHeatHazeTracker::kMaxPlumes];
    };
    static_assert(sizeof(FireHeatHazeUbo) == 128 + 32 * FireHeatHazeTracker::kMaxPlumes);

    const bool fire_haze_wanted =
        settings.fire_heat_haze.load(std::memory_order_relaxed) &&
        ((dbg_npfx_mask & (1u << 9)) == 0u);
    u32 fire_haze_plume_count = 0u;
    FireHeatHazeUbo fire_haze_ubo{};
    if (!fire_haze_wanted) {
        if (!FireHeatHazeTracker::RtEmissiveActive()) {
            FireHeatHazeTracker::Get().Clear();
        }
    } else if (has_depth && camera_motion && fire_haze_copy_pipeline && fire_haze_plume_pipeline) {
        const auto cam_snap = camera_motion->SnapshotForSsr();
        if (cam_snap.valid) {
            std::array<GpuFireHeatPlume, FireHeatHazeTracker::kMaxPlumes> plumes{};
            fire_haze_plume_count =
                FireHeatHazeTracker::Get().BuildRenderPlumes(cam_snap.view, cam_snap.proj, plumes);
            if (fire_haze_plume_count > 0u) {
                std::memcpy(fire_haze_ubo.view_row, cam_snap.view.data(), 12 * sizeof(float));
                std::memcpy(fire_haze_ubo.inv_view_row, cam_snap.inv_view.data(),
                            12 * sizeof(float));
                std::memcpy(fire_haze_ubo.proj, cam_snap.proj.data(), 4 * sizeof(float));
                const u64 now_ns = static_cast<u64>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
                if (fire_haze_start_ns == 0u) {
                    fire_haze_start_ns = now_ns;
                }
                u64 effective_ns = now_ns;
                if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
                    if (fire_haze_freeze_start_ns == 0u) {
                        fire_haze_freeze_start_ns = now_ns;
                    }
                    effective_ns = fire_haze_freeze_start_ns;
                } else if (fire_haze_freeze_start_ns != 0u) {
                    if (now_ns > fire_haze_freeze_start_ns) {
                        fire_haze_start_ns += (now_ns - fire_haze_freeze_start_ns);
                    }
                    fire_haze_freeze_start_ns = 0u;
                }
                const float t_sec = static_cast<float>(
                    static_cast<double>(effective_ns > fire_haze_start_ns
                                            ? (effective_ns - fire_haze_start_ns)
                                            : 0u) *
                    1e-9);
                fire_haze_ubo.screen_time[0] = static_cast<float>(render_extent.width);
                fire_haze_ubo.screen_time[1] = static_cast<float>(render_extent.height);
                fire_haze_ubo.screen_time[2] = t_sec;
                fire_haze_ubo.screen_time[3] = 1.0f;
                std::memcpy(fire_haze_ubo.plumes, plumes.data(),
                            fire_haze_plume_count * sizeof(GpuFireHeatPlume));
            }
        }
    }
    const bool fire_haze_active =
        (fire_haze_plume_count > 0u) &&
        EnsureFireHazeTarget(render_extent.width, render_extent.height);

    // True 16-bit Pre-Tonemap FP16 Native HDR10 capture (allocated lazily only when HDR10 is active).
    // Active across ALL AA modes (including FXAA / SMAA 1x / SMAA T2x) and ALL output resolutions
    // (including 1280x800 Steam Deck OLED): TemporalUpscaler snapshots the finished post-AA/RCAS
    // pre-HUD SDR frame via CapturePreHudSnapshot() right before Scaleform HUD draws.
    const bool want_native_hdr = settings.hdr_swapchain_active.load(std::memory_order_relaxed) &&
                                 settings.hdr_native.load(std::memory_order_relaxed);
    const bool native_hdr_active =
        want_native_hdr && EnsureNativeHdrTargets(final_out_extent.width, final_out_extent.height);
    if (!native_hdr_active) {
        InvalidateNativeHdrOutput();
    } else if (!logged_native_hdr) {
        logged_native_hdr = true;
        std::printf("NativePostFX: True Pre-Tonemap FP16 Native HDR10 active (%ux%u, MRT-3 with "
                    "paper-white HUD isolation)\n",
                    final_out_extent.width, final_out_extent.height);
    }

    const bool fuse_postfx = can_fuse_postfx && (mb_active || dof_active);
    const vk::Pipeline active_tm_pipe =
        fuse_postfx
            ? (native_hdr_active ? GetOrCreateTonemapFusedHdrPipeline(out_image.info.pixel_format)
                                 : GetOrCreateTonemapFusedPipeline(out_image.info.pixel_format))
            : (native_hdr_active ? GetOrCreateTonemapHdrPipeline(out_image.info.pixel_format)
                                 : tonemap_pipe);
    if (!active_tm_pipe) {
        return false;
    }
    if (fuse_postfx && !logged_postfx_fusion) {
        logged_postfx_fusion = true;
        std::printf("NativePostFX: 3-in-1 Pass Fusion active (MotionBlur+DoF+Tonemap -> 1 "
                    "full-res pass, BB_POSTFX_FUSION=0 to disable)\n");
    }

    if (!reduced_proxy && !(wants_prepost_hdr && aa_res.executed)) {
        runtime.Transit(&hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
    }
    if ((mb_active || dof_active || fire_haze_active) && has_depth && depth_id && !reduced_proxy) {
        auto& depth_image = texture_cache.GetImage(depth_id);
        runtime.Transit(&depth_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
    }
    if (mb_active && has_vel && vel_id && !vel_transited_early) {
        auto& vel_image = texture_cache.GetImage(vel_id);
        bool used_vel_proxy = false;
        if (reduced_proxy && runtime.scene_targets &&
            runtime.scene_targets->ProxyCurrent(vel_image, 0u)) {
            if (const auto vp = runtime.scene_targets->SampleProxy(vel_image, vel_view_info)) {
                vel_view = vp->view;
                used_vel_proxy = true;
            }
        }
        if (!used_vel_proxy) {
            runtime.Transit(&vel_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
        }
    }
    if (lut3d_active && lut_id) {
        auto& lut_image = texture_cache.GetImage(lut_id);
        runtime.Transit(&lut_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
    }
    runtime.FlushBarriers();

    // Determine exact RGBA vs BGRA export from GNM ColorBuffer swizzle & Vulkan format.
    const auto swz = col_buf.Swizzle();
    const bool bgra_export =
        (swz.r == Gcn::CompSwizzle::Blue && swz.b == Gcn::CompSwizzle::Red) &&
        (out_image.info.pixel_format == vk::Format::eR8G8B8A8Unorm ||
         out_image.info.pixel_format == vk::Format::eR8G8B8A8Srgb);

    // Prepare shared exposure/optics scalars.
    const float safe_gamma = (args.gamma > 0.1f && args.gamma < 10.0f) ? args.gamma : 2.2f;
    const float safe_lum_scale =
        (args.scene_lum_scale > 0.01f && args.scene_lum_scale < 100.0f) ? args.scene_lum_scale
                                                                        : 1.0f;
    // Yebis2 (eboot.bin 0xbe8f60: vdivss 0x6b0(%r12), %xmm0, %xmm0) DIVIDES by SceneLuminanceScale!
    const float inv_lum_scale = 1.0f / safe_lum_scale;
    // Exact PS4 Yebis2 Optical Vignette tangent (boot.bin 0xbffb69..0xbffb95 & 0xbff339..0xbff37e):
    // base reference is tan(pi / 8 = 22.5 deg) = 0.41421356, blended toward tan(fov_y / 2) by
    // vig_fov_dep, then scaled linearly by vig_power for natural cos^4(theta) = 1 / (1 + |d|^2)^2.
    const float safe_fov = std::clamp(args.fov_y_rad, 0.2f, 2.5f);
    const float fov_dep = std::clamp(args.vig_fov_dep, 0.0f, 1.0f);
    const float tan_half_fov = std::tan(0.5f * safe_fov);
    const float vig_power =
        ((dbg_npfx_mask & (1u << 6)) == 0u && args.vig_power > 0.0f) ? args.vig_power : 0.0f;
    const float vig_tan = (0.41421356f * (1.0f - fov_dep) + tan_half_fov * fov_dep) * vig_power;
    const float aspect = (args.aspect > 0.2f && args.aspect < 6.0f)
                             ? args.aspect
                             : (float(final_out_extent.width) / float(final_out_extent.height));

    // Opt-in diagnostic log (`BB_POSTFX_LOG=1`) of live GPARAM values for 1:1 Yebis2 parity tuning.
    static const bool s_postfx_log =
        (std::getenv("BB_POSTFX_LOG") != nullptr && std::getenv("BB_POSTFX_LOG")[0] == '1');
    if (s_postfx_log) {
        static u32 s_last_flags = 0xFFFFFFFFu;
        static int s_last_tone_type = -999;
        static float s_last_exp = -1.0f;
        static float s_last_tf = -1.0f;
        static float s_last_lum = -1.0f;
        const bool changed = (args.flags != s_last_flags) || (args.tone_type != s_last_tone_type) ||
                             (std::abs(args.exposure - s_last_exp) > 0.02f) ||
                             (std::abs(args.tone_factor - s_last_tf) > 0.02f) ||
                             (std::abs(args.scene_lum_scale - s_last_lum) > 0.02f);
        if (changed) {
            s_last_flags = args.flags;
            s_last_tone_type = args.tone_type;
            s_last_exp = args.exposure;
            s_last_tf = args.tone_factor;
            s_last_lum = args.scene_lum_scale;
            std::printf(
                "[NativePostFX] flags=0x%x toneType=%d exp=%.4f gamma=%.4f toneFac=%.4f "
                "filmic=%.4f lumScale=%.4f midGray=%.4f vig=(%.3f,%.3f) "
                "bloom=(on=%d lum=%.3f thr=%.3f rad=%.3f) "
                "mb=(on=%d cam=%d obj=%d timeR=%.3f maxL=%.3f vScale=%.3f hasD=%d hasV=%d vel=%u:%ux%u) "
                "dof=(on=%d cust=%d/%d/%d foc=%.2f f=%.2f near=%.1f..%.1f:%.2f*%.2f far=%.1f..%.1f:%.2f*%.2f cut=%.1f z=%.2f..%.0f) "
                "hdrFmt=%u outFmt=%u bgra=%d lut3d=%d preAA=%d (%ux%u->%ux%u)\n",
                args.flags, args.tone_type, args.exposure, args.gamma, args.tone_factor,
                args.filmic_contrast, args.scene_lum_scale, args.middle_gray, args.vig_power,
                args.vig_fov_dep, bloom_flag_on ? 1 : 0, args.bloom_luminance, args.bloom_threshold,
                args.bloom_radius_scale, mb_active ? 1 : 0, mb_cam_lvl, mb_obj_lvl,
                args.mb_time_ratio, args.mb_max_len, args.mb_vel_scale, has_depth ? 1 : 0,
                has_vel ? 1 : 0, vel_fmt_dbg, vel_w_dbg, vel_h_dbg, dof_active ? 1 : 0,
                (args.flags & BbCp::DirectVk::kNativePostFlagDofCustom) ? 1 : 0,
                (args.flags & BbCp::DirectVk::kNativePostFlagDofNearCust) ? 1 : 0,
                (args.flags & BbCp::DirectVk::kNativePostFlagDofFarCust) ? 1 : 0,
                args.dof_focus_dist, args.dof_fstop, args.dof_near_start, args.dof_near_end,
                args.dof_near_coc_size, args.dof_near_coc_scale, args.dof_far_start,
                args.dof_far_end, args.dof_far_coc_size, args.dof_far_coc_scale,
                args.dof_far_cutoff, args.dof_view_near_z, args.dof_view_far_z,
                u32(hdr_image.info.pixel_format), u32(out_image.info.pixel_format),
                bgra_export ? 1 : 0, lut3d_active ? 1 : 0, wants_prepost_hdr ? 1 : 0,
                render_extent.width, render_extent.height, final_out_extent.width,
                final_out_extent.height);
        }
    }

    auto& stream = buffer_cache.GetStreamBuffer();
    const vk::Buffer ubo_buffer = stream.Handle();

    // Execute 3D depth-guarded bonfire / world-fire thermal heat haze right after temporal AA/upscale
    // (sharp native-res refraction, zero TAA/FSR/DLSS ghosting, zero Bloom dependency, 0.000 ms
    // whenever no bonfires are visible on screen).
    if (fire_haze_active) {
        const u64 haze_ubo_offset = stream.Copy(&fire_haze_ubo, sizeof(fire_haze_ubo), 256);
        const vk::Image haze_dst_img = vk::Image(fire_haze_hdr);
        const vk::ImageView haze_dst_view = *fire_haze_hdr_view;
        const vk::ImageView haze_src_view = src_hdr_view;
        const vk::ImageLayout haze_src_layout = src_hdr_layout;
        const vk::ImageView haze_depth_view = depth_view;
        const vk::ImageLayout haze_depth_layout = depth_read_layout;
        const vk::Extent2D haze_ext = render_extent;
        const vk::Pipeline copy_pipe = *fire_haze_copy_pipeline;
        const vk::PipelineLayout copy_pl = *fire_haze_copy_layout;
        const vk::Pipeline plume_pipe = *fire_haze_plume_pipeline;
        const vk::PipelineLayout plume_pl = *fire_haze_plume_layout;
        const vk::Sampler samp = *linear_sampler;
        const u32 plume_cnt = fire_haze_plume_count;

        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            prof->Mark(MakeGpuProfilerResKey(0x9A71FE03ULL, haze_ext.width, haze_ext.height),
                       [haze_ext, plume_cnt] {
                           return fmt::format(
                               "NativePostFX: FireHeatHaze 3D {}x{} ({} plumes) [VULKAN-NATIVE]",
                               haze_ext.width, haze_ext.height, plume_cnt);
                       });
        }

        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier2 to_att{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eColorAttachmentRead,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = haze_dst_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_att});

            const vk::RenderingAttachmentInfo color_att{
                .imageView = haze_dst_view,
                .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .loadOp = vk::AttachmentLoadOp::eDontCare,
                .storeOp = vk::AttachmentStoreOp::eStore,
            };
            const vk::RenderingInfo rinfo{
                .renderArea = {{0, 0}, haze_ext},
                .layerCount = 1,
                .colorAttachmentCount = 1,
                .pColorAttachments = &color_att,
            };
            cmdbuf.beginRendering(rinfo);
            const vk::Viewport vp{0.0f, 0.0f, float(haze_ext.width), float(haze_ext.height), 0.0f,
                                  1.0f};
            const vk::Rect2D sc{{0, 0}, haze_ext};
            cmdbuf.setViewport(0, vp);
            cmdbuf.setScissor(0, sc);

            // 1. Lossless FP16 HDR copy (keeps src_hdr_img untouched & layout-safe for all upscalers).
            const vk::DescriptorImageInfo src_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = haze_src_view,
                .imageLayout = haze_src_layout,
            };
            const vk::WriteDescriptorSet copy_w{
                .dstBinding = 0,
                .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = &src_info,
            };
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, copy_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, copy_pl, 0, copy_w);
            cmdbuf.draw(3u, 1u, 0u, 0u);

            // 2. Instanced 3D depth-guarded rising thermal refraction plumes.
            const vk::DescriptorBufferInfo ubo_info{
                .buffer = ubo_buffer,
                .offset = haze_ubo_offset,
                .range = sizeof(FireHeatHazeUbo),
            };
            const vk::DescriptorImageInfo depth_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = haze_depth_view,
                .imageLayout = haze_depth_layout,
            };
            const vk::DescriptorImageInfo samp_info{
                .sampler = samp,
                .imageView = VK_NULL_HANDLE,
                .imageLayout = vk::ImageLayout::eUndefined,
            };
            const std::array<vk::WriteDescriptorSet, 4> plume_ws{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &ubo_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &src_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &depth_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, plume_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, plume_pl, 0, plume_ws);
            cmdbuf.draw(6u, plume_cnt, 0u, 0u);

            cmdbuf.endRendering();

            const vk::ImageMemoryBarrier2 to_ro{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = haze_dst_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
        });

        src_hdr_img = haze_dst_img;
        src_hdr_view = haze_dst_view;
        src_hdr_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    }

    // Prepare Step 3 Motion Blur UBO (independent FPS-normalized Camera & Object scales).
    u64 mb_ubo_offset = 0u;
    if (mb_active) {
        static constexpr float kMbMult[4] = {0.0f, 0.45f, 1.00f, 1.75f};
        static constexpr float kLenMult[4] = {0.0f, 0.65f, 1.00f, 1.60f};
        // Use exact Q4.4 quantization latched for Pass 0x2e (`buf_offsets[37]`) on this frame
        // so `obj_ndc_30 - cam_ndc_30` cancels to 0.000 on static NPCs even across FPS spikes!
        const int fps_q4_int = fps_q4_int_now;
        const float fps_q4 = float(fps_q4_int) * 0.0625f;
        const float time_ratio =
            (std::isfinite(args.mb_time_ratio) && args.mb_time_ratio >= 0.0f &&
             args.mb_time_ratio <= 4.0f)
                ? args.mb_time_ratio
                : 0.5f;
        const float max_len_ndc =
            (std::isfinite(args.mb_max_len) && args.mb_max_len >= 0.0f && args.mb_max_len <= 2.0f)
                ? args.mb_max_len
                : 0.06f;
        const float max_len_uv = max_len_ndc * 0.5f;
        const float vel_scale =
            (args.mb_vel_scale > 0.05f && args.mb_vel_scale <= 5.0f) ? args.mb_vel_scale : 1.0f;
        const float obj_boost =
            std::clamp(settings.native_mb_obj_boost.load(std::memory_order_relaxed), 0.25f, 4.0f);
        // Exact PS4 30-FPS Object Motion Blur shutter ratio: BlurTimeRatio * 1.45 (~0.138 in
        // Hunter's Dream, matching PS4 original rather than over-amplifying by raw MotionBlurScale=4.0).
        const float obj_time_scale = std::clamp(time_ratio * 1.45f, 0.10f, 0.28f);

        // When Frame Generation is active, attenuate pre-interpolation stochastic IGN Motion Blur
        // shutter so Optical Flow and Frame Interpolation track crisp limb/weapon silhouettes
        // instead of warping pre-blurred streaks into double contours.
        const int fg_mult = fg_wanted_now
                                ? BbSettings::FrameGenMultiplier(BbSettings::EffectiveFrameGen())
                                : 1;
        const float fg_scale = (fg_mult >= 2) ? (2.0f / float(fg_mult)) : 1.0f;
        const float fg_cam_damp = (fg_mult >= 2) ? (0.45f * fg_scale) : 1.0f;
        const float fg_obj_damp = (fg_mult >= 2) ? (0.25f * fg_scale) : 1.0f;
        MbVelUbo mb_ubo{};
        std::memcpy(mb_ubo.clip_to_prev, args.clip_to_prev_clip, sizeof(mb_ubo.clip_to_prev));
        mb_ubo.params0[0] = time_ratio * fps_q4 * kMbMult[mb_cam_lvl] * fg_cam_damp;
        mb_ubo.params0[1] = obj_time_scale * kMbMult[mb_obj_lvl] * obj_boost * fg_obj_damp;
        mb_ubo.params0[2] = std::clamp(max_len_uv * kLenMult[mb_cam_lvl] * fg_cam_damp, 0.004f, 0.09f);
        mb_ubo.params0[3] = std::clamp(max_len_uv * 1.25f * kLenMult[mb_obj_lvl] * fg_obj_damp, 0.004f, 0.11f);
        mb_ubo.params1[0] = fps_q4;
        mb_ubo.params1[1] = 0.25f;   // Exact inverse of Pass 0x2e Native PostFX enc_scale = 4.0
        mb_ubo.params1[2] = 0.0065f; // NDC deadzone (~3.3 LSB) crushes 8-bit static NPC residual noise
        mb_ubo.params1[3] = 0.0f;
        mb_ubo.dims_flags[0] = mb_vel_extent.width;
        mb_ubo.dims_flags[1] = mb_vel_extent.height;
        mb_ubo.dims_flags[2] = (mb_cam_active ? 1u : 0u) | (mb_obj_active ? 2u : 0u) |
                               (has_depth ? 4u : 0u) | (has_vel ? 8u : 0u);
        mb_ubo.dims_flags[3] = 0u;
        mb_ubo_offset = stream.Copy(&mb_ubo, sizeof(mb_ubo), 256);
    }

    // Prepare Step 4 Depth of Field UBO (exact Bloodborne thin-lens + CustomDof from live GPARAM).
    u64 dof_ubo_offset = 0u;
    float dof_max_coc_uv = 0.018f;
    if (dof_active) {
        const float ccd_diag_m =
            std::clamp(args.dof_ccd_diag_mm > 1.0f ? args.dof_ccd_diag_mm : 43.267f, 5.0f, 120.0f) *
            0.001f;
        const float sensor_h_m = ccd_diag_m / std::sqrt(aspect * aspect + 1.0f);
        const float focal_m = 0.5f * sensor_h_m / std::max(tan_half_fov, 0.05f);
        const float fstop =
            (std::isfinite(args.dof_fstop) && args.dof_fstop > 1e-3f)
                ? std::clamp(args.dof_fstop, 0.1f, 128.0f)
                : 5.6f;
        const float dof_str =
            std::clamp(settings.native_dof_strength.load(std::memory_order_relaxed), 0.0f, 3.0f);
        const float dof_dist =
            std::clamp(settings.native_dof_distance.load(std::memory_order_relaxed), 0.25f, 3.0f);
        const int dof_style =
            std::clamp(settings.native_dof_mode.load(std::memory_order_relaxed), 0, 1);
        const bool dof_true_dist = (dof_style == 1);
        const float focus_dist = std::clamp(
            args.dof_focus_dist > 0.05f ? args.dof_focus_dist : 10.0f, 0.1f, 5000.0f);
        const float aperture_m = focal_m / fstop;
        // Signed CoC in screen-height UV radius (0.5 * diameter / sensor_h_m -> radius).
        const float phys_coc_factor =
            0.5f * dof_str * (aperture_m * focal_m) /
            (std::max(focus_dist - focal_m, 0.05f) * std::max(sensor_h_m, 1e-4f));

        // Exact PS4 Yebis2 1-level aperture calibration (`eboot.bin 0x21d7be0`, `0xc58610`,
        // `0xc58818`, `0xc59af0`): Bloodborne clamps Yebis2 to ApertureFrontNumLevels = 1 and
        // ApertureBackNumLevels = 1 on all scenes, executing a single half-res 7-tap aperture
        // filter (~3.15 half-res px diameter at 1080p -> ~0.00583 screen-height diameter).
        // Converting Yebis2 CoC to our circular optical disk radius with `0.25f` calibrates
        // `1.00x` DoF Strength to PS4 parity across all 32 normal gameplay maps (0.0028..0.0072
        // -> 0.00070..0.00180 UV radius), while capping gameplay CustomDoF at PS4's Level-1
        // ceiling (`0.00185f` UV, or `0.0032f` UV for close-up cutscenes / physical thin-lens)
        // keeps outlier GPARAMs like Fishing Hamlet `m36_00_0000` (0.47 * 0.073 = 0.03431,
        // 6.35x normal maps) crisp on the Nightmare Sun with zero ring-ghosted rain streaks.
        constexpr float kCustomCocToUvRadius = 0.25f;
        const bool dof_custom_on = (args.flags & BbCp::DirectVk::kNativePostFlagDofCustom) != 0u;
        const float near_start = std::max(args.dof_near_start, 0.0f);
        const float near_end = std::max(args.dof_near_end, near_start + 1e-3f);
        const float near_coc_uv =
            kCustomCocToUvRadius * std::max(args.dof_near_coc_size, 0.0f) * dof_str;
        const float near_scale = std::clamp(args.dof_near_coc_scale, 0.0f, 2.0f);

        const float far_start = std::max(args.dof_far_start, 0.0f);
        const float far_end = std::max(args.dof_far_end, far_start + 1e-3f);
        const float far_coc_uv =
            kCustomCocToUvRadius * std::max(args.dof_far_coc_size, 0.0f) * dof_str;
        const float far_scale = std::clamp(args.dof_far_coc_scale, 0.0f, 2.0f);

        // Note: `args.dof_scale` (`param + 0x1d8`) is Yebis2's `BackgroundMaskThreshold` (0.1f),
        // NOT a blur-radius scale — never multiply `dof_max_coc_uv` by `dof_scale / 0.5f` (which
        // divided the cap by 5x and crushed 1.00x gameplay DoF to ~0.0004 UV).
        const float bg_mask_thresh = std::clamp(args.dof_scale > 0.01f ? args.dof_scale : 0.1f, 0.01f, 0.5f);
        const float raw_far_prod = std::max(args.dof_far_coc_size, 0.0f) * far_scale;
        const bool is_closeup_cinematic =
            !dof_custom_on || (far_start < 20.0f && raw_far_prod > 0.10f) || (near_end > 0.05f);
        const float base_max_coc_uv = is_closeup_cinematic ? 0.0032f : 0.00185f;
        dof_max_coc_uv = std::clamp(base_max_coc_uv * dof_str, 0.0004f, 0.014f);

        u32 dof_mode = 0u;
        if ((args.flags & BbCp::DirectVk::kNativePostFlagDofCustom) != 0u) dof_mode |= 1u;
        if ((args.flags & BbCp::DirectVk::kNativePostFlagDofNearCust) != 0u) dof_mode |= 2u;
        if ((args.flags & BbCp::DirectVk::kNativePostFlagDofFarCust) != 0u) dof_mode |= 4u;
        if ((args.flags & BbCp::DirectVk::kNativePostFlagDofAutoFocus) != 0u) dof_mode |= 8u;
        if (dof_true_dist) dof_mode |= 16u;

        DofUbo dof_ubo{};
        dof_ubo.clip_phys[0] = std::max(args.dof_view_near_z, 0.01f);
        dof_ubo.clip_phys[1] = std::max(args.dof_view_far_z, dof_ubo.clip_phys[0] + 1.0f);
        dof_ubo.clip_phys[2] = focus_dist;
        dof_ubo.clip_phys[3] = phys_coc_factor;
        dof_ubo.near_params[0] = near_start;
        dof_ubo.near_params[1] = near_end;
        dof_ubo.near_params[2] = near_coc_uv;
        dof_ubo.near_params[3] = near_scale;
        dof_ubo.far_params[0] = far_start;
        dof_ubo.far_params[1] = far_end;
        dof_ubo.far_params[2] = far_coc_uv;
        dof_ubo.far_params[3] = far_scale;
        dof_ubo.misc_params[0] = std::max(args.dof_far_cutoff, 0.0f);
        dof_ubo.misc_params[1] = dof_max_coc_uv;
        dof_ubo.misc_params[2] = aspect;
        dof_ubo.misc_params[3] = bg_mask_thresh;
        dof_ubo.dims_flags[0] = dof_half_extent.width;
        dof_ubo.dims_flags[1] = dof_half_extent.height;
        dof_ubo.dims_flags[2] = render_extent.width;
        dof_ubo.dims_flags[3] = render_extent.height;
        dof_ubo.mode_flags[0] = dof_mode;
        dof_ubo.mode_flags[1] = args.frame_index;
        dof_ubo.mode_flags[2] = 0u;
        dof_ubo.mode_flags[3] = 0u;
        dof_ubo.depth_jitter[0] = aa_res.executed ? frame_depth_jitter[0] : 0.0f;
        dof_ubo.depth_jitter[1] = aa_res.executed ? frame_depth_jitter[1] : 0.0f;
        dof_ubo.depth_jitter[2] = dof_dist;
        dof_ubo.depth_jitter[3] = dof_str;
        dof_ubo_offset = stream.Copy(&dof_ubo, sizeof(dof_ubo), 256);
    } else if (fuse_postfx) {
        DofUbo zero_dof{};
        zero_dof.clip_phys[0] = std::max(args.dof_view_near_z, 0.01f);
        zero_dof.clip_phys[1] = std::max(args.dof_view_far_z, zero_dof.clip_phys[0] + 1.0f);
        zero_dof.depth_jitter[2] = 1.0f;
        zero_dof.depth_jitter[3] = 1.0f;
        dof_ubo_offset = stream.Copy(&zero_dof, sizeof(zero_dof), 256);
    }

    const bool need_clear = !gpu_state_cleared;
    gpu_state_cleared = true;

    const vk::Sampler samp = *linear_sampler;
    const vk::Sampler bloom_samp = *bloom_border_sampler;
    const vk::Image dummy_img = vk::Image(dummy_lut3d);
    const vk::Image dummy_blk_img = vk::Image(dummy_black_2d);
    const vk::Buffer h_buf = hist_buf;
    const vk::Buffer e_buf = exp_state_buf;
    const vk::Pipeline h_pipe = *hist_pipeline;
    const vk::PipelineLayout h_layout = *hist_layout;
    const vk::Pipeline ae_pipe = *auto_exp_pipeline;
    const vk::PipelineLayout ae_layout = *auto_exp_layout;
    const vk::Pipeline bd_pipe = *bloom_down_pipeline;
    const vk::PipelineLayout bd_layout = *bloom_down_layout;
    const vk::Pipeline bu_pipe = *bloom_up_pipeline;
    const vk::PipelineLayout bu_layout = *bloom_up_layout;
    const vk::Pipeline mv_pipe = *mb_vel_pipeline;
    const vk::PipelineLayout mv_layout = *mb_vel_layout;
    const vk::Pipeline mb_pipe = *mb_blur_pipeline;
    const vk::PipelineLayout mb_layout = *mb_blur_layout;
    const vk::Pipeline dc_pipe = *dof_coc_pipeline;
    const vk::PipelineLayout dc_layout = *dof_coc_layout;
    const vk::Pipeline db_pipe = *dof_bokeh_pipeline;
    const vk::PipelineLayout db_layout = *dof_bokeh_layout;
    const vk::Pipeline dm_pipe = *dof_comp_pipeline;
    const vk::PipelineLayout dm_layout = *dof_comp_layout;
    const vk::PipelineLayout tm_layout = *tonemap_layout;
    const vk::PipelineLayout tm_fused_layout = *tonemap_fused_layout;

    const bool mb_full = mb_active && !fuse_postfx;
    const bool dof_full = dof_active && !fuse_postfx;
    const vk::Image mb_v_img = mb_active ? vk::Image(mb_vel_img) : vk::Image{};
    const vk::ImageView mb_v_view = mb_active ? *mb_vel_view : *dummy_black_2d_view;
    const vk::Extent2D mb_v_ext = mb_vel_extent;
    const vk::Image mb_tm_img = mb_active ? vk::Image(mb_tile_max_img) : vk::Image{};
    const vk::ImageView mb_tm_view = mb_active ? *mb_tile_max_view : *dummy_black_2d_view;
    const vk::Image mb_c_img = mb_full ? vk::Image(mb_color_img) : vk::Image{};
    const vk::ImageView mb_c_view = mb_full ? *mb_color_view : src_hdr_view;
    const vk::ImageView after_mb_view = mb_full ? mb_c_view : src_hdr_view;
    const vk::ImageLayout after_mb_layout =
        mb_full ? vk::ImageLayout::eShaderReadOnlyOptimal : src_hdr_layout;

    const vk::Image d_coc_img = dof_active ? vk::Image(dof_coc_img) : vk::Image{};
    const vk::ImageView d_coc_view = dof_active ? *dof_coc_view : *dummy_black_2d_view;
    const vk::Image d_bok_img = dof_active ? vk::Image(dof_bokeh_img) : vk::Image{};
    const vk::ImageView d_bok_view = dof_active ? *dof_bokeh_view : *dummy_black_2d_view;
    const vk::Extent2D d_half_ext = dof_half_extent;
    const vk::Image d_col_img = dof_full ? vk::Image(dof_color_img) : vk::Image{};
    const vk::ImageView d_col_view = dof_full ? *dof_color_view : after_mb_view;
    vk::ImageView post_scene_view = dof_full ? d_col_view : after_mb_view;
    vk::ImageLayout post_scene_layout =
        dof_full ? vk::ImageLayout::eShaderReadOnlyOptimal : after_mb_layout;
    const DofBokehPush dof_bokeh_pc{
        .width = d_half_ext.width,
        .height = d_half_ext.height,
        .inv_aspect = (aspect > 0.1f) ? (1.0f / aspect) : (9.0f / 16.0f),
        .max_coc_uv = dof_max_coc_uv,
        .frame_index = args.frame_index,
        .reserved = 0u,
    };

    const MbBlurPush mb_blur_pc{
        .width = render_extent.width,
        .height = render_extent.height,
        .inv_vel_w = (mb_v_ext.width > 0u) ? (1.0f / float(mb_v_ext.width)) : 0.0f,
        .inv_vel_h = (mb_v_ext.height > 0u) ? (1.0f / float(mb_v_ext.height)) : 0.0f,
        .frame_index = args.frame_index,
        .flags = (mb_cam_active ? 1u : 0u) | (mb_obj_active ? 2u : 0u) | (mb_debug_vis ? 4u : 0u),
    };

    if (need_clear) {
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            cmdbuf.fillBuffer(h_buf, 0, kHistBufBytes, 0u);
            cmdbuf.fillBuffer(e_buf, 0, kExpStateBufBytes, 0u);
            const vk::ImageMemoryBarrier2 blk_to_clear{
                .srcStageMask = vk::PipelineStageFlagBits2::eNone,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eClear,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = dummy_blk_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({
                .imageMemoryBarrierCount = 1,
                .pImageMemoryBarriers = &blk_to_clear,
            });
            const vk::ClearColorValue zero_col{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
            const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
            cmdbuf.clearColorImage(dummy_blk_img, vk::ImageLayout::eTransferDstOptimal, &zero_col,
                                   1, &one_range);

            const std::array<vk::ImageMemoryBarrier2, 2> dummy_bars{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eNone,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = dummy_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eClear,
                 .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                                 vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = dummy_blk_img,
                 .subresourceRange = one_range},
            }};
            const vk::MemoryBarrier2 buf_bar{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eShaderWrite,
            };
            cmdbuf.pipelineBarrier2({
                .memoryBarrierCount = 1,
                .pMemoryBarriers = &buf_bar,
                .imageMemoryBarrierCount = u32(dummy_bars.size()),
                .pImageMemoryBarriers = dummy_bars.data(),
            });
        });
    }

    const vk::ImageView raw_hdr_view = src_hdr_view;
    const vk::ImageLayout raw_hdr_layout = src_hdr_layout;
    // Match Yebis2 SetToneMapParams (eboot.bin 0xbd4d56: exposure = max(exposure, FLT_MIN)):
    // cutscenes (Gehrman s21_00_0040 shot 309, s21_00_0000, s24_00_0030, s28_00_0040) fade to pure
    // black by driving manual ToneMapExposure to 0.0f — never substitute 1.0f for 0.0f!
    const float manual_exp =
        (std::isfinite(args.exposure) && args.exposure >= 0.0f) ? args.exposure : 1.0f;

    // Metering rect from GPARAM (width, height, offX, offY).
    const float mw = (args.meter_rect[0] > 0.05f && args.meter_rect[0] <= 1.0f) ? args.meter_rect[0]
                                                                                 : 1.0f;
    const float mh = (args.meter_rect[1] > 0.05f && args.meter_rect[1] <= 1.0f) ? args.meter_rect[1]
                                                                                 : 1.0f;
    const float mcx = 0.5f + std::clamp(args.meter_rect[2], -0.45f, 0.45f);
    const float mcy = 0.5f + std::clamp(args.meter_rect[3], -0.45f, 0.45f);
    const u32 hist_stride = 4u;
    const HistPush hist_pc{
        .width = post_aa_extent.width,
        .height = post_aa_extent.height,
        .min_log_lum = kMinLogLum,
        .inv_log_lum_range = 1.0f / kLogLumRange,
        .meter_min_x = std::clamp(mcx - 0.5f * mw, 0.0f, 1.0f),
        .meter_min_y = std::clamp(mcy - 0.5f * mh, 0.0f, 1.0f),
        .meter_max_x = std::clamp(mcx + 0.5f * mw, 0.0f, 1.0f),
        .meter_max_y = std::clamp(mcy + 0.5f * mh, 0.0f, 1.0f),
        .scene_lum_scale = inv_lum_scale,
        .stride = hist_stride,
    };

    const float bright_rate = std::clamp(
        (args.adapt_scale > 1e-4f ? args.adapt_scale : 0.1f) * 18.0f, 0.5f, 12.0f);
    const float dark_raw = (args.dark_scale > 1e-4f) ? args.dark_scale : args.adapt_scale;
    const float dark_rate = std::clamp((dark_raw > 1e-4f ? dark_raw : 0.05f) * 12.0f, 0.25f, 10.0f);
    const float bright_lim = (args.adapt_speed_limit > 1e-4f) ? args.adapt_speed_limit : 4.0f;
    const float dark_lim =
        (args.dark_speed_limit > 1e-4f) ? args.dark_speed_limit : bright_lim;

    const AutoExpPush auto_exp_pc{
        .min_log_lum = kMinLogLum,
        .log_lum_range = kLogLumRange,
        .middle_gray = (args.middle_gray > 1e-3f && args.middle_gray <= 2.0f) ? args.middle_gray
                                                                               : 0.18f,
        .min_exposure = (std::isfinite(args.min_exposure) && args.min_exposure >= 1e-4f)
                            ? args.min_exposure
                            : 0.05f,
        .max_exposure = (std::isfinite(args.max_exposure) && args.max_exposure >= 1e-4f)
                            ? args.max_exposure
                            : 16.0f,
        .manual_exposure = manual_exp,
        .dt_sec = std::clamp(args.delta_time_sec, 1e-4f, 0.25f),
        .bright_adapt_rate = bright_rate,
        .dark_adapt_rate = dark_rate,
        .bright_speed_limit = bright_lim,
        .dark_speed_limit = dark_lim,
        .flags = (auto_exp_on ? 1u : 0u) | (reset_history ? 2u : 0u),
    };

    const vk::ImageView bloom_final_view =
        bloom_on ? *bloom_up_mip_views[0] : *dummy_black_2d_view;
    const vk::Image bloom_img = bloom_on ? vk::Image(bloom_pyramid) : vk::Image{};
    const vk::Image bloom_up_img = bloom_on ? vk::Image(bloom_up_pyramid) : vk::Image{};
    const u32 gparam_bloom_levels =
        (args.bloom_reserved > 0u && args.bloom_reserved <= 8u) ? args.bloom_reserved : 8u;
    // PS4 Yebis2 (eboot.bin 0xbfa2f9..0xbfa386 & 0xc00ad5): m_nNumSubLevels = 2 keeps levels 0 & 1
    // at 1/4-res, so N glare levels span max(N - 1, 1) distinct resolution scales (1/4..1/256 for
    // N = 8; 1/4..1/16 for N = 4). Half-Res adds mip 0 (1/2-res) for smooth reconstruction.
    const u32 yebis_scales = (gparam_bloom_levels > 1u) ? (gparam_bloom_levels - 1u) : 1u;
    const u32 level_cap_mips =
        std::clamp(yebis_scales + (bloom_half_res ? 1u : 0u), 2u, kMaxBloomMips);
    const int dbg_mip_cap = settings.dbg_npfx_bloom_mip_cap.load(std::memory_order_relaxed);
    const u32 eff_level_cap =
        (dbg_mip_cap >= 2 && dbg_mip_cap <= int(kMaxBloomMips))
            ? std::min(level_cap_mips, static_cast<u32>(dbg_mip_cap))
            : level_cap_mips;
    const u32 b_mips =
        bloom_on ? std::clamp(std::min(bloom_mip_count, eff_level_cap), 2u, kMaxBloomMips) : 0u;
    std::array<vk::ImageView, kMaxBloomMips> b_views{};
    std::array<vk::ImageView, kMaxBloomMips> bu_views{};
    std::array<vk::Extent2D, kMaxBloomMips> b_extents{};
    if (bloom_on) {
        for (u32 i = 0; i < b_mips; ++i) {
            b_views[i] = *bloom_mip_views[i];
            bu_views[i] = *bloom_up_mip_views[i];
            b_extents[i] = bloom_mip_extents[i];
        }
    }

    // Exact PS4 Yebis2 GlareThreshold (eboot.bin 0xbff7d6..0xc28362): most Bloodborne night/indoor
    // maps (Hemwick, Central Yharnam Night, Cathedral Ward, Woods, Chalice, DLC) use 0.05..0.10,
    // so never clamp with an artificial 0.20 floor!
    const float bloom_thr_mult =
        std::clamp(settings.native_bloom_threshold.load(std::memory_order_relaxed), 0.25f, 4.00f);
    const float bloom_thr = std::clamp(args.bloom_threshold * bloom_thr_mult, 0.0f, 8.00f);
    const float bloom_knee = 0.0f;
    const float bloom_inv_luma_gam = ComputeYebisInvBloomLuminanceGamma(args.bloom_luma_gamma);
    const float bloom_remap = std::clamp(args.bloom_remap, 0.0f, kYebisBloomRemapMax);
    const float bloom_rad_scale =
        std::clamp(args.bloom_radius_scale > 0.05f ? args.bloom_radius_scale : 1.0f, 0.35f, 4.0f);
    const float bloom_disp =
        std::clamp(args.bloom_dispersion > 0.05f ? args.bloom_dispersion : 1.0f, 0.25f, 2.5f);
    const float bloom_disp_pow = std::pow(bloom_disp, 0.25f);
    // Exact PS4 Yebis2 equal-octave weights (eboot.bin 0xc0078d, 0xc00ad5 & 0xc014ce..0xc01667):
    //   - Float HDR sets decay = 1.0 across all octaves (eliminates coarsest-mip haze spike).
    //   - m_nNumSubLevels = 2 keeps BOTH levels 0 & 1 at 1/4-res (weight 2.0 on q0_mip) and 1
    //     level per coarser octave 1/8..1/256 (weight 1.0 each), so total DC == N for all N >= 2
    //     and every octave carries its exact 0.035 * GlareLuminance share without excess wide bleed.
    //   - Half-Res mip 0 (1/2-res) uses cur_weight = 0.0 (pure smooth 13-tap circular Gaussian
    //     reconstruction from mip 1..N + tight fire_a for Heat Haze), skipping LDS blur on 75%
    //     of upsample pixels while matching Yebis2's exact 1/4-res top-octave radius.
    std::array<float, kMaxBloomMips> bloom_up_w_arr{};
    std::array<float, kMaxBloomMips> bloom_cur_w_arr{};
    float bloom_pyramid_dc = 1.0f;
    if (bloom_on && b_mips >= 2u) {
        const int q0_mip = bloom_half_res ? 1 : 0;
        for (int mip = int(b_mips) - 2; mip >= 0; --mip) {
            float uw = 1.0f * bloom_disp_pow;
            float cw = 1.0f;
            if (mip < q0_mip) {
                uw = 1.0f;
                cw = 0.0f;
            } else if (mip == q0_mip && gparam_bloom_levels >= 2u) {
                cw = 2.0f;
            }
            bloom_up_w_arr[u32(mip)] = uw;
            bloom_cur_w_arr[u32(mip)] = cw;
            bloom_pyramid_dc = cw + uw * bloom_pyramid_dc;
        }
    }
    // Linearly track GPARAM GaussianRadiusScale (eboot.bin 0xc009c0..0xc00f00 & 0xc461eb):
    // Maps like Hemwick Night (m22_00_0001) set GaussianRadiusScale = 0.5 for crisp local halos
    // (L0 ~ 4 px @ 1080p), standard maps use 1.0 (L0 ~ 7 px), and dreamy maps use 2.0 (~9-10 px).
    const float bloom_lds_sigma = std::clamp(0.95f * bloom_rad_scale, 0.45f, 1.45f);
    const float inv_2sig2 = 0.5f / (bloom_lds_sigma * bloom_lds_sigma);
    const float k_lds_1 = std::exp(-1.0f * inv_2sig2);
    const float k_lds_2 = std::exp(-4.0f * inv_2sig2);
    const float inv_lds_sum = 1.0f / (1.0f + 2.0f * k_lds_1 + 2.0f * k_lds_2);
    const bool dbg_no_lds_blur = (dbg_npfx_mask & (1u << 11)) != 0u;
    const float bloom_lds_w0 = dbg_no_lds_blur ? 1.0f : (1.0f * inv_lds_sum);
    const float bloom_lds_w1 = dbg_no_lds_blur ? 0.0f : (k_lds_1 * inv_lds_sum);
    const float bloom_lds_w2 = dbg_no_lds_blur ? 0.0f : (k_lds_2 * inv_lds_sum);
    const float bloom_up_rad_scale = std::clamp(0.85f * bloom_rad_scale, 0.42f, 1.45f);

    auto record_bloom_autoexp =
        [=](vk::CommandBuffer cmdbuf, vk::ImageView bloom_src_view,
            vk::ImageLayout bloom_src_layout, bool on_async_queue) {
            const vk::PipelineStageFlags2 init_src_stage =
                on_async_queue ? vk::PipelineStageFlagBits2::eTopOfPipe
                               : (vk::PipelineStageFlagBits2::eComputeShader |
                                  vk::PipelineStageFlagBits2::eFragmentShader);
            const vk::PipelineStageFlags2 read_dst_stage =
                on_async_queue ? vk::PipelineStageFlagBits2::eComputeShader
                               : (vk::PipelineStageFlagBits2::eComputeShader |
                                  vk::PipelineStageFlagBits2::eFragmentShader);
            const bool fused_hist = bloom_on && auto_exp_on;
            const vk::DescriptorBufferInfo hist_info{
                .buffer = h_buf,
                .offset = 0,
                .range = kHistBufBytes,
            };
            const vk::DescriptorBufferInfo exp_info{
                .buffer = e_buf,
                .offset = 0,
                .range = kExpStateBufBytes,
            };
            const std::array<vk::WriteDescriptorSet, 2> ae_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer,
                 .pBufferInfo = &hist_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer,
                 .pBufferInfo = &exp_info},
            }};

            // Standalone Auto-Exposure path (only when Bloom is OFF; when Bloom is ON, histogram is
            // fused directly into bloom_down mip 0 with zero extra HDR texture reads).
            if (auto_exp_on && !fused_hist) {
                const vk::DescriptorImageInfo hdr_info{
                    .sampler = VK_NULL_HANDLE,
                    .imageView = raw_hdr_view,
                    .imageLayout = raw_hdr_layout,
                };
                const vk::DescriptorImageInfo samp_info{
                    .sampler = samp,
                    .imageView = VK_NULL_HANDLE,
                    .imageLayout = vk::ImageLayout::eUndefined,
                };
                const std::array<vk::WriteDescriptorSet, 3> hist_writes{{
                    {.dstBinding = 0,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eSampledImage,
                     .pImageInfo = &hdr_info},
                    {.dstBinding = 1,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eSampler,
                     .pImageInfo = &samp_info},
                    {.dstBinding = 2,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageBuffer,
                     .pBufferInfo = &hist_info},
                }};
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, h_pipe);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, h_layout, 0,
                                            hist_writes);
                cmdbuf.pushConstants(h_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(HistPush), &hist_pc);
                const u32 sample_w = (post_aa_extent.width + hist_stride - 1u) / hist_stride;
                const u32 sample_h = (post_aa_extent.height + hist_stride - 1u) / hist_stride;
                cmdbuf.dispatch((sample_w + 15u) / 16u, (sample_h + 15u) / 16u, 1u);

                const vk::MemoryBarrier2 hist_to_ae{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                     vk::AccessFlagBits2::eShaderWrite,
                };
                cmdbuf.pipelineBarrier2(
                    {.memoryBarrierCount = 1, .pMemoryBarriers = &hist_to_ae});

                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ae_pipe);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, ae_layout, 0,
                                            ae_writes);
                cmdbuf.pushConstants(ae_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(AutoExpPush), &auto_exp_pc);
                cmdbuf.dispatch(1u, 1u, 1u);

                if (!on_async_queue) {
                    const vk::MemoryBarrier2 ae_to_next{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                        .dstStageMask = read_dst_stage,
                        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                    };
                    cmdbuf.pipelineBarrier2(
                        {.memoryBarrierCount = 1, .pMemoryBarriers = &ae_to_next});
                }
            }

            // Pass 2b (Compute): FP16 True-Gaussian 8-mip Bloom Pyramid with
            // EGPUSSF_ADDRESS_BORDERBLACK border padding and fused Auto-Exposure Histogram in mip 0.
            if (bloom_on) {
                const vk::DescriptorImageInfo samp_info{
                    .sampler = bloom_samp,
                    .imageView = VK_NULL_HANDLE,
                    .imageLayout = vk::ImageLayout::eUndefined,
                };

                // Transition all bloom downsample + upsample mips to eGeneral in ONE batched barrier.
                const std::array<vk::ImageMemoryBarrier2, 2> all_mips_to_storage{{
                    {.srcStageMask = init_src_stage,
                     .srcAccessMask = vk::AccessFlagBits2::eNone,
                     .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                     .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                     .oldLayout = vk::ImageLayout::eUndefined,
                     .newLayout = vk::ImageLayout::eGeneral,
                     .image = bloom_img,
                     .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, b_mips, 0, 1}},
                    {.srcStageMask = init_src_stage,
                     .srcAccessMask = vk::AccessFlagBits2::eNone,
                     .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                     .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                     .oldLayout = vk::ImageLayout::eUndefined,
                     .newLayout = vk::ImageLayout::eGeneral,
                     .image = bloom_up_img,
                     .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0,
                                          std::max(b_mips - 1u, 1u), 0, 1}},
                }};
                cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = u32(all_mips_to_storage.size()),
                     .pImageMemoryBarriers = all_mips_to_storage.data()});

                // Downsample chain: mip 0 (prefilter + Karis + fused AutoExp hist) -> mip 1..b_mips-1.
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, bd_pipe);
                for (u32 mip = 0; mip < b_mips; ++mip) {
                    const vk::ImageView src_v = (mip == 0u) ? bloom_src_view : b_views[mip - 1u];
                    const vk::ImageLayout src_l =
                        (mip == 0u) ? bloom_src_layout : vk::ImageLayout::eShaderReadOnlyOptimal;
                    const vk::Extent2D src_ext =
                        (mip == 0u) ? post_aa_extent : b_extents[mip - 1u];
                    const vk::Extent2D dst_ext = b_extents[mip];

                    const vk::DescriptorImageInfo src_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = src_v,
                        .imageLayout = src_l,
                    };
                    const vk::DescriptorImageInfo dst_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = b_views[mip],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo raw_hdr_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = raw_hdr_view,
                        .imageLayout = raw_hdr_layout,
                    };
                    const std::array<vk::WriteDescriptorSet, 6> bd_writes{{
                        {.dstBinding = 0,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &src_info},
                        {.dstBinding = 1,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampler,
                         .pImageInfo = &samp_info},
                        {.dstBinding = 2,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageImage,
                         .pImageInfo = &dst_info},
                        {.dstBinding = 3,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageBuffer,
                         .pBufferInfo = &exp_info},
                        {.dstBinding = 4,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &raw_hdr_info},
                        {.dstBinding = 5,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageBuffer,
                         .pBufferInfo = &hist_info},
                    }};
                    const BloomDownPush bd_pc{
                        .dst_w = dst_ext.width,
                        .dst_h = dst_ext.height,
                        .inv_src_w = 1.0f / float(src_ext.width),
                        .inv_src_h = 1.0f / float(src_ext.height),
                        .manual_exposure = manual_exp,
                        .inv_scene_lum_scale = inv_lum_scale,
                        .threshold = bloom_thr,
                        .knee = bloom_knee,
                        .luma_gamma = 1.0f,
                        .remap_factor = bloom_remap,
                        .flags = ((mip == 0u) ? 1u : 0u) | (auto_exp_on ? 2u : 0u) |
                                 ((mip == 0u && fused_hist) ? 8u : 0u) |
                                 ((mip == 0u && fused_hist &&
                                   (post_aa_extent.width / std::max(dst_ext.width, 1u)) >= 3u)
                                      ? 16u
                                      : 0u) |
                                 ((mip == 0u && bloom_src_view == raw_hdr_view) ? 32u : 0u),
                        .min_log_lum = hist_pc.min_log_lum,
                        .inv_log_lum_range = hist_pc.inv_log_lum_range,
                        .meter_min_x = hist_pc.meter_min_x,
                        .meter_min_y = hist_pc.meter_min_y,
                        .meter_max_x = hist_pc.meter_max_x,
                        .meter_max_y = hist_pc.meter_max_y,
                    };
                    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, bd_layout, 0,
                                                bd_writes);
                    cmdbuf.pushConstants(bd_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                         sizeof(BloomDownPush), &bd_pc);
                    cmdbuf.dispatch((dst_ext.width + 15u) / 16u, (dst_ext.height + 15u) / 16u, 1u);

                    const vk::ImageMemoryBarrier2 to_sampled{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                        .dstStageMask = read_dst_stage,
                        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                        .oldLayout = vk::ImageLayout::eGeneral,
                        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                        .image = bloom_img,
                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, mip, 1, 0, 1},
                    };
                    if (mip == 0u && fused_hist) {
                        const vk::MemoryBarrier2 hist_to_ae{
                            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                            .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                             vk::AccessFlagBits2::eShaderWrite,
                        };
                        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,
                                                 .pMemoryBarriers = &hist_to_ae,
                                                 .imageMemoryBarrierCount = 1,
                                                 .pImageMemoryBarriers = &to_sampled});
                        // Dispatch 1x1x1 Auto-Exposure reduction concurrently with bloom mips 1..4!
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ae_pipe);
                        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, ae_layout, 0,
                                                    ae_writes);
                        cmdbuf.pushConstants(ae_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                             sizeof(AutoExpPush), &auto_exp_pc);
                        cmdbuf.dispatch(1u, 1u, 1u);
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, bd_pipe);
                    } else {
                        cmdbuf.pipelineBarrier2(
                            {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_sampled});
                    }
                }

                // Upsample chain: coarsest mip -> ... -> 1 -> 0 (13-tap concentric Gaussian +
                // race-free separate write pyramid `bloom_up_img` reading immutable `bloom_img`).
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, bu_pipe);
                for (int mip = int(b_mips) - 2; mip >= 0; --mip) {
                    const u32 umip = u32(mip);
                    const vk::Extent2D dst_ext = b_extents[umip];
                    const vk::ImageView lower_v =
                        (umip + 1u == b_mips - 1u) ? b_views[umip + 1u] : bu_views[umip + 1u];
                    const vk::DescriptorImageInfo lower_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = lower_v,
                        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    };
                    const vk::DescriptorImageInfo dst_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = bu_views[umip],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo cur_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = b_views[umip],
                        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    };
                    const std::array<vk::WriteDescriptorSet, 4> bu_writes{{
                        {.dstBinding = 0,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &lower_info},
                        {.dstBinding = 1,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampler,
                         .pImageInfo = &samp_info},
                        {.dstBinding = 2,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageImage,
                         .pImageInfo = &dst_info},
                        {.dstBinding = 3,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &cur_info},
                    }};
                    const float lower_inv_h =
                        1.0f / float(std::max(b_extents[umip + 1u].height, 1u));
                    // 13-tap concentric circular Gaussian scaled linearly by GPARAM
                    // GaussianRadiusScale (0.5 -> 0.42, 1.0 -> 0.85, 2.0 -> 1.45; 0 ripples).
                    const float rad_y = lower_inv_h * bloom_up_rad_scale;
                    const float rad_x = rad_y / aspect;
                    const BloomUpPush bu_pc{
                        .dst_w = dst_ext.width,
                        .dst_h = dst_ext.height,
                        .radius_x = rad_x,
                        .radius_y = rad_y,
                        .up_weight = bloom_up_w_arr[umip],
                        .cur_weight = bloom_cur_w_arr[umip],
                        .lds_w0 = bloom_lds_w0,
                        .lds_w1 = bloom_lds_w1,
                        .lds_w2 = bloom_lds_w2,
                    };
                    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, bu_layout, 0,
                                                bu_writes);
                    cmdbuf.pushConstants(bu_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                         sizeof(BloomUpPush), &bu_pc);
                    cmdbuf.dispatch((dst_ext.width + 15u) / 16u, (dst_ext.height + 15u) / 16u, 1u);

                    const bool final_async_mip0 = (umip == 0u && on_async_queue);
                    const vk::ImageMemoryBarrier2 to_sampled{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                        .dstStageMask = final_async_mip0 ? vk::PipelineStageFlagBits2::eNone
                                                         : read_dst_stage,
                        .dstAccessMask = final_async_mip0 ? vk::AccessFlagBits2::eNone
                                                          : vk::AccessFlagBits2::eShaderRead,
                        .oldLayout = vk::ImageLayout::eGeneral,
                        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                        .image = bloom_up_img,
                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, umip, 1, 0, 1},
                    };
                    if (umip == 0u && fused_hist && !on_async_queue) {
                        const vk::MemoryBarrier2 ae_to_tonemap{
                            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                            .dstStageMask = read_dst_stage,
                            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                        };
                        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,
                                                 .pMemoryBarriers = &ae_to_tonemap,
                                                 .imageMemoryBarrierCount = 1,
                                                 .pImageMemoryBarriers = &to_sampled});
                    } else {
                        cmdbuf.pipelineBarrier2(
                            {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_sampled});
                    }
                }
            }
        };

    // Sprint 1 Async Compute Overlap #2: when the Linear HDR input image is eConcurrent across
    // Graphics + Async Compute (either Upscaler `output_image` when `aa_res.executed`, or the
    // guest FP16 HDR render target / SceneTargets proxy under FXAA / SMAA / Native Off) AND
    // MotionBlur or DoF will run on Graphics (~0.08..0.18 ms window), dispatch the entire 5-mip
    // Bloom + Fused Auto-Exposure chain onto the dedicated Async Compute Queue right now so its
    // low-occupancy mip dispatches hide completely behind MotionBlur + DoF!
    const bool src_hdr_concurrent =
        aa_res.executed ||
        (raw_hdr_layout == vk::ImageLayout::eShaderReadOnlyOptimal && hdr_image.backing &&
         hdr_image.backing->image.image_ci.sharingMode == vk::SharingMode::eConcurrent);
    const int dbg_async_ov = settings.dbg_npfx_async_bloom.load(std::memory_order_relaxed);
    const bool async_bloom_allowed =
        (dbg_async_ov == 2) ? true : ((dbg_async_ov == 1) ? false : AsyncBloomEnabled());
    const bool run_bloom_async = async_compute && async_compute->Available() &&
                                 async_bloom_allowed && (auto_exp_on || bloom_on) &&
                                 (mb_active || dof_active) && src_hdr_concurrent && !need_clear;
    u64 bloom_async_tick = 0u;
    if (run_bloom_async) {
        bloom_async_tick = async_compute->FlushGraphicsAndSubmit(
            scheduler, vk::PipelineStageFlagBits2::eComputeShader,
            [record_bloom_autoexp, raw_hdr_view, raw_hdr_layout](vk::CommandBuffer cmdbuf) {
                record_bloom_autoexp(cmdbuf, raw_hdr_view, raw_hdr_layout, true);
            });
        BbStats::async_compute_bloom_waves.fetch_add(1u, std::memory_order_relaxed);
        if (!logged_async_bloom) {
            logged_async_bloom = true;
            std::printf("NativePostFX: Async Compute Bloom+AutoExp overlap active behind "
                        "MotionBlur+DoF (%s, BB_ASYNC_POSTFX_BLOOM=0 to disable)\n",
                        aa_res.executed ? "upscaler-HDR" : "native-HDR");
        }
    }

    // Pass 0 (Compute): Native 16-tap Bilateral IGN Motion Blur (Camera Depth + Object velWrap).
    if (mb_active) {
        GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Post_MotionBlur);
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            prof->Mark(MakeGpuProfilerResKey(0x9A71FE10ULL, render_extent.width,
                                             render_extent.height),
                       [render_extent] {
                           return fmt::format("NativePostFX: MotionBlur {}x{} [VULKAN-NATIVE]",
                                              render_extent.width, render_extent.height);
                       });
        }
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
            const std::array<vk::ImageMemoryBarrier2, 2> vel_to_write{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = mb_v_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = mb_tm_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(vel_to_write.size()),
                                     .pImageMemoryBarriers = vel_to_write.data()});

            const vk::DescriptorImageInfo d_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = depth_view,
                .imageLayout = depth_read_layout,
            };
            const vk::DescriptorImageInfo v_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = vel_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo samp_info{
                .sampler = samp,
                .imageView = VK_NULL_HANDLE,
                .imageLayout = vk::ImageLayout::eUndefined,
            };
            const vk::DescriptorImageInfo out_v_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_v_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const vk::DescriptorImageInfo out_tm_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_tm_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const vk::DescriptorBufferInfo mb_ubo_info{
                .buffer = ubo_buffer,
                .offset = mb_ubo_offset,
                .range = sizeof(MbVelUbo),
            };
            const std::array<vk::WriteDescriptorSet, 6> mv_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &d_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &v_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &out_v_info},
                {.dstBinding = 4,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &mb_ubo_info},
                {.dstBinding = 5,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &out_tm_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, mv_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, mv_layout, 0, mv_writes);
            cmdbuf.dispatch((mb_v_ext.width + 15u) / 16u, (mb_v_ext.height + 15u) / 16u, 1u);

            if (fuse_postfx) {
                // Fused 3-in-1 path: transition half-res velocity + tile_max directly for the
                // fused Tonemap fragment pass (dstStage=eFragmentShader lets downstream half-res
                // DoF compute dispatches overlap concurrently with mb_vel!).
                const std::array<vk::ImageMemoryBarrier2, 2> vel_to_frag{{
                    {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                     .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                     .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                     .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                     .oldLayout = vk::ImageLayout::eGeneral,
                     .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                     .image = mb_v_img,
                     .subresourceRange = one_range},
                    {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                     .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                     .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                     .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                     .oldLayout = vk::ImageLayout::eGeneral,
                     .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                     .image = mb_tm_img,
                     .subresourceRange = one_range},
                }};
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(vel_to_frag.size()),
                                         .pImageMemoryBarriers = vel_to_frag.data()});
                return;
            }

            const std::array<vk::ImageMemoryBarrier2, 3> vel_done_bars{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eGeneral,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = mb_v_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eGeneral,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = mb_tm_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = mb_c_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(vel_done_bars.size()),
                                     .pImageMemoryBarriers = vel_done_bars.data()});

            const vk::DescriptorImageInfo hdr_in_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = src_hdr_view,
                .imageLayout = src_hdr_layout,
            };
            const vk::DescriptorImageInfo vel_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_v_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo tm_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_tm_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo mb_out_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_c_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 5> mb_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &hdr_in_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &vel_read_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &mb_out_info},
                {.dstBinding = 4,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &tm_read_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, mb_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, mb_layout, 0, mb_writes);
            cmdbuf.pushConstants(mb_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(MbBlurPush),
                                 &mb_blur_pc);
            cmdbuf.dispatch((render_extent.width + 15u) / 16u, (render_extent.height + 15u) / 16u, 1u);

            const vk::ImageMemoryBarrier2 mb_to_sampled{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = mb_c_img,
                .subresourceRange = one_range,
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &mb_to_sampled});
        });
    }

    // Pass 0b (Compute): Native Resolution-Independent FP16 Bokeh Depth of Field (3 passes).
    if (dof_active) {
        GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Post_DoF);
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            prof->Mark(MakeGpuProfilerResKey(0x9A71FE11ULL, render_extent.width,
                                             render_extent.height),
                       [render_extent] {
                           return fmt::format("NativePostFX: DoF {}x{} [VULKAN-NATIVE]",
                                              render_extent.width, render_extent.height);
                       });
        }
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
            const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
            const vk::DescriptorImageInfo samp_info{
                .sampler = samp,
                .imageView = VK_NULL_HANDLE,
                .imageLayout = vk::ImageLayout::eUndefined,
            };
            const vk::DescriptorBufferInfo dof_ubo_info{
                .buffer = ubo_buffer,
                .offset = dof_ubo_offset,
                .range = sizeof(DofUbo),
            };
            const vk::DescriptorImageInfo scene_in_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = after_mb_view,
                .imageLayout = after_mb_layout,
            };
            const vk::DescriptorImageInfo depth_in_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = depth_view,
                .imageLayout = depth_read_layout,
            };

            // 0b-1: Half-res CoC + Karis-weighted HDR pre-filter.
            const vk::ImageMemoryBarrier2 coc_to_write{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = d_coc_img,
                .subresourceRange = one_range,
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &coc_to_write});

            const vk::DescriptorImageInfo coc_out_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_coc_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 5> dc_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &scene_in_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &depth_in_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &coc_out_info},
                {.dstBinding = 4,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &dof_ubo_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, dc_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, dc_layout, 0, dc_writes);
            cmdbuf.dispatch((d_half_ext.width + 15u) / 16u, (d_half_ext.height + 15u) / 16u, 1u);

            // 0b-2: Half-res 24-tap Golden-Angle Vogel Disk Bokeh gather.
            const std::array<vk::ImageMemoryBarrier2, 2> coc_done_bars{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eGeneral,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = d_coc_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = d_bok_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(coc_done_bars.size()),
                                     .pImageMemoryBarriers = coc_done_bars.data()});

            const vk::DescriptorImageInfo coc_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_coc_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo bok_out_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_bok_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 3> db_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &coc_read_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &bok_out_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, db_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, db_layout, 0, db_writes);
            cmdbuf.pushConstants(db_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(DofBokehPush), &dof_bokeh_pc);
            cmdbuf.dispatch((d_half_ext.width + 15u) / 16u, (d_half_ext.height + 15u) / 16u, 1u);

            if (fuse_postfx) {
                // Fused 3-in-1 path: transition half-res bokeh directly for fused Tonemap pass,
                // skipping the full-res dof_comp compute dispatch and dof_color_img write.
                const vk::ImageMemoryBarrier2 bok_to_frag{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .oldLayout = vk::ImageLayout::eGeneral,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = d_bok_img,
                    .subresourceRange = one_range,
                };
                cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bok_to_frag});
                return;
            }

            // 0b-3: Full-res bilateral composite (preserves native 1440p/4K sharp silhouettes).
            const std::array<vk::ImageMemoryBarrier2, 2> bok_done_bars{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eGeneral,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = d_bok_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                 vk::PipelineStageFlagBits2::eFragmentShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = d_col_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(bok_done_bars.size()),
                                     .pImageMemoryBarriers = bok_done_bars.data()});

            const vk::DescriptorImageInfo bok_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_bok_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo dof_out_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_col_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 7> dm_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &scene_in_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &depth_in_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &bok_read_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 4,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &dof_out_info},
                {.dstBinding = 5,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &dof_ubo_info},
                {.dstBinding = 6,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &coc_read_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, dm_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, dm_layout, 0, dm_writes);
            cmdbuf.dispatch((render_extent.width + 15u) / 16u, (render_extent.height + 15u) / 16u,
                            1u);

            const vk::ImageMemoryBarrier2 dof_to_sampled{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = d_col_img,
                .subresourceRange = one_range,
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &dof_to_sampled});
        });
    }

    // Wait for Async Compute Bloom+AutoExp right before Tonemap (after flushing MotionBlur + DoF
    // so both ran concurrently on the GPU).
    if (bloom_async_tick != 0u) {
        scheduler.EndRendering();
        scheduler.Flush();
        scheduler.AddNextSubmitWait(async_compute->SemaphoreHandle(), bloom_async_tick,
                                    vk::PipelineStageFlagBits::eFragmentShader);
    }

    // Prepare final output target (direct ui_image on upscaled/FG frames, reduced SceneTargets
    // proxy when Upscaler is Off at a lower live output resolution, or native guest out_image).
    // Tonemap overwrites 100% of out_id (or ui_image on its behalf), so clear any stale guest
    // CMASK fast-clear state on out_id before downstream passes bind it.
    texture_cache.TouchMeta(col_buf.CmaskAddress(), out_view_obj.info.range.base.layer, false);
    const bool use_ui_target = aa_res.executed && aa_res.use_ui_target && aa_res.ui_image &&
                               aa_res.ui_view;
    vk::ImageView final_out_view = *out_view_obj.image_view;
    vk::Image final_out_ui_img{};
    if (use_ui_target) {
        final_out_view = aa_res.ui_view;
        final_out_ui_img = aa_res.ui_image;
    } else {
        if (VideoCore::True(out_image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
            texture_cache.DemoteDirectImmutable(out_id);
        }
        bool bound_reduced_proxy = false;
        if (use_reduced_out_proxy && upscaler) {
            const auto out_proxy = upscaler->AcquireReducedColorAttachment(
                out_id, out_desc.view_info, /*discard_contents=*/true);
            if (out_proxy.view && out_proxy.extent == final_out_extent) {
                final_out_view = out_proxy.view;
                out_image.usage.render_target = 1u;
                bound_reduced_proxy = true;
            }
        }
        if (!bound_reduced_proxy) {
            final_out_extent = out_extent;
            if (native_hdr_active && final_out_extent != native_hdr_extent) {
                (void)EnsureNativeHdrTargets(final_out_extent.width, final_out_extent.height);
            }
            runtime.Transit(&out_image, vk::ImageLayout::eColorAttachmentOptimal,
                            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                            vk::AccessFlagBits2::eColorAttachmentWrite);
            runtime.FlushBarriers();
        }
    }

    u32 shader_flags = 0u;
    if (lut3d_active) shader_flags |= kShaderFlagLut3d;
    if (auto_exp_on) shader_flags |= kShaderFlagAutoExp;
    if (ca_on) shader_flags |= kShaderFlagCa;
    if (true_black_on) shader_flags |= kShaderFlagTrueBlack;
    if (bgra_export) shader_flags |= kShaderFlagBgraExport;
    if (bloom_on) shader_flags |= kShaderFlagBloom;
    if (fuse_postfx && mb_active) shader_flags |= kShaderFlagMbFused;
    if (fuse_postfx && dof_active) shader_flags |= kShaderFlagDofFused;
    if (ca_on && ca_classic_mode) shader_flags |= kShaderFlagCaClassic;

    float c832 = 1.0f;
    float c833 = 0.0f;
    ComputeYebisSensitometricParams(args.filmic_contrast, c832, c833);

    // Exact PS4 Yebis2 Bloom composite weight (eboot.bin 0xc0132f..0xc01667, 0xbfa2f9 & 0xc6df70):
    //   total_dc_gain = 0.035 * GlareLuminance * GlareShapeScale * GlareNumLevels
    // Dividing by `bloom_pyramid_dc` makes total Bloom energy 100% invariant to resolution and
    // Half-Res vs Quarter-Res mip count, while `native_bloom_intensity = 1.00` = exact PS4 parity.
    const float bloom_int_scale =
        std::clamp(settings.native_bloom_intensity.load(std::memory_order_relaxed), 0.0f, 2.50f);
    const float shape_bloom_scale =
        (args.glare_shape >= 0 && args.glare_shape < int(kYebisGlareShapeBloomScale.size()))
            ? kYebisGlareShapeBloomScale[static_cast<size_t>(args.glare_shape)]
            : 1.0f;
    const float yebis_eff_levels = static_cast<float>(gparam_bloom_levels);
    const float yebis_bloom_gain =
        (0.035f * yebis_eff_levels * shape_bloom_scale) / std::max(bloom_pyramid_dc, 1e-3f);
    const float bloom_intensity =
        (bloom_on && bloom_int_scale > 1e-5f)
            ? std::clamp(args.bloom_luminance * yebis_bloom_gain, 0.0f, 8.0f)
            : 0.0f;

    TonemapUbo ubo{};
    ubo.tone_params[0] = manual_exp;
    ubo.tone_params[1] = 1.0f / safe_gamma;
    ubo.tone_params[2] = c832;
    ubo.tone_params[3] = c833;
    ubo.scene_vig[0] = inv_lum_scale;
    ubo.scene_vig[1] = vig_power;
    ubo.scene_vig[2] = vig_tan;
    ubo.scene_vig[3] = aspect;
    ubo.color_corr[0] = args.hue_rad;
    ubo.color_corr[1] = (args.saturation >= 0.0f) ? args.saturation : 1.0f;
    ubo.color_corr[2] = (args.value_scale >= 0.0f) ? args.value_scale : 1.0f;
    ubo.color_corr[3] = (args.contrast >= 0.0f) ? args.contrast : 1.0f;
    float ca_lat_x = args.ca_lat_disp[0];
    float ca_lat_y = args.ca_lat_disp[1];
    const float ca_uni_x = args.ca_uni_disp[0];
    const float ca_uni_y = args.ca_uni_disp[1];
    if (ca_on && (ca_lat_x * ca_lat_x + ca_lat_y * ca_lat_y +
                  ca_uni_x * ca_uni_x + ca_uni_y * ca_uni_y) < 1e-10f) {
        // Retail Bloodborne standard map lateral dispersion (0.006 across 95% of maps)
        // when a sub-zone falls back to default.gparam.
        ca_lat_x = 0.006f;
    }
    ubo.ca_params[0] = ca_lat_x;
    ubo.ca_params[1] = ca_lat_y;
    ubo.ca_params[2] = ca_uni_x;
    ubo.ca_params[3] = ca_uni_y;
    ubo.bloom_params[0] = bloom_intensity;
    ubo.bloom_params[1] = 1.0f / static_cast<float>(std::max(final_out_extent.width, 1u));
    ubo.bloom_params[2] = 0.0f;
    ubo.bloom_params[3] = 1.0f / static_cast<float>(std::max(final_out_extent.height, 1u));
    ubo.flags_misc[0] = shader_flags;
    ubo.flags_misc[1] = static_cast<u32>(std::max(args.tone_type, 0));
    ubo.flags_misc[2] = static_cast<u32>(std::clamp(args.ca_wave_samples, 3, 7));
    ubo.flags_misc[3] = args.frame_index;
    float hdr_xa = 0.45f;
    float hdr_slope = 1.0f;
    float hdr_ya = 0.45f;
    if (native_hdr_active) {
        ComputeYebisHdrAnchor(args.tone_type, c832, c833, hdr_xa, hdr_slope, hdr_ya);
    }
    ubo.hdr_params[0] = hdr_xa;
    ubo.hdr_params[1] = hdr_slope;
    ubo.hdr_params[2] =
        std::clamp(settings.hdr_color_preserve.load(std::memory_order_relaxed), 0.0f, 1.0f);
    ubo.hdr_params[3] = hdr_ya;
    ubo.bloom_extra[0] = bloom_inv_luma_gam;
    ubo.bloom_extra[1] = bloom_int_scale;
    ubo.bloom_extra[2] = ca_on ? ca_int_scale : 0.0f;
    ubo.bloom_extra[3] = ca_falloff;
    const u64 ubo_offset = stream.Copy(&ubo, sizeof(ubo), 256);

    // Pass 1 & 2 (Compute, synchronous fallback when Async Compute Bloom did not run):
    if ((auto_exp_on || bloom_on) && bloom_async_tick == 0u) {
        GpuProfiler::HudMarkPass(&scheduler, bloom_on ? BbStats::GpuSub_Post_BloomGlare
                                                      : BbStats::GpuSub_Post_TonemapLut);
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            prof->Mark(MakeGpuProfilerResKey(bloom_on ? 0x9A71FE12ULL : 0x9A71FE14ULL,
                                             post_aa_extent.width, post_aa_extent.height),
                       [post_aa_extent, bloom_on] {
                           return bloom_on
                                      ? fmt::format(
                                            "NativePostFX: Bloom+AutoExp {}x{} [VULKAN-NATIVE]",
                                            post_aa_extent.width, post_aa_extent.height)
                                      : fmt::format(
                                            "NativePostFX: AutoExposure {}x{} [VULKAN-NATIVE]",
                                            post_aa_extent.width, post_aa_extent.height);
                       });
        }
        const vk::ImageView sync_bloom_view =
            (dbg_npfx_mask & (1u << 10)) ? raw_hdr_view : post_scene_view;
        const vk::ImageLayout sync_bloom_layout =
            (dbg_npfx_mask & (1u << 10)) ? raw_hdr_layout : post_scene_layout;
        scheduler.Record([record_bloom_autoexp, sync_bloom_view,
                          sync_bloom_layout](vk::CommandBuffer cmdbuf) {
            record_bloom_autoexp(cmdbuf, sync_bloom_view, sync_bloom_layout, false);
        });
    }

    // Pass 3 (Graphics): Unified Tonemap + Bloom + Original 3D LUT + CA + Vignette + True Black
    // (or 3-in-1 Fused MotionBlur + DoF Composite + Tonemap when fuse_postfx is active).
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Post_TonemapLut);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A71FE13ULL, final_out_extent.width,
                                         final_out_extent.height,
                                         (bloom_on ? 1u : 0u) | (fuse_postfx ? 2u : 0u)),
                   [final_out_extent, bloom_on, fuse_postfx] {
                       return fmt::format("NativePostFX: {} {}x{} [Bloom:{}] [VULKAN-NATIVE]",
                                          fuse_postfx ? "Fused(MB+DoF+Tonemap+LUT)" : "Tonemap+LUT",
                                          final_out_extent.width, final_out_extent.height,
                                          bloom_on ? 1 : 0);
                   });
    }
    const FusedPostPush fused_pc{
        .width = final_out_extent.width,
        .height = final_out_extent.height,
        .inv_vel_w = mb_blur_pc.inv_vel_w,
        .inv_vel_h = mb_blur_pc.inv_vel_h,
    };
    const vk::Image nhdr_img = native_hdr_active ? vk::Image(native_hdr_img) : vk::Image{};
    const vk::ImageView nhdr_view = native_hdr_active ? *native_hdr_view : vk::ImageView{};
    const vk::Image phud_img = native_hdr_active ? vk::Image(pre_hud_sdr_img) : vk::Image{};
    const vk::ImageView phud_view = native_hdr_active ? *pre_hud_sdr_view : vk::ImageView{};
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange one_range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        if (native_hdr_active) {
            const std::array<vk::ImageMemoryBarrier2, 2> hdr_to_att{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                                 vk::PipelineStageFlagBits2::eComputeShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                 .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                 .image = nhdr_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                 .srcAccessMask = vk::AccessFlagBits2::eNone,
                 .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                 .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                 .image = phud_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(hdr_to_att.size()),
                                     .pImageMemoryBarriers = hdr_to_att.data()});
        }
        const vk::DescriptorImageInfo hdr_info{
            .sampler = VK_NULL_HANDLE,
            .imageView = post_scene_view,
            .imageLayout = post_scene_layout,
        };
        const vk::DescriptorImageInfo lut_info{
            .sampler = VK_NULL_HANDLE,
            .imageView = lut_view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const vk::DescriptorImageInfo samp_info{
            .sampler = samp,
            .imageView = VK_NULL_HANDLE,
            .imageLayout = vk::ImageLayout::eUndefined,
        };
        const vk::DescriptorBufferInfo exp_info{
            .buffer = e_buf,
            .offset = 0,
            .range = kExpStateBufBytes,
        };
        const vk::DescriptorBufferInfo ubo_info{
            .buffer = ubo_buffer,
            .offset = ubo_offset,
            .range = sizeof(TonemapUbo),
        };
        const vk::DescriptorImageInfo bloom_info{
            .sampler = VK_NULL_HANDLE,
            .imageView = bloom_final_view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const std::array<vk::RenderingAttachmentInfo, 3> color_atts{{
            {.imageView = final_out_view,
             .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
             .loadOp = vk::AttachmentLoadOp::eDontCare,
             .storeOp = vk::AttachmentStoreOp::eStore},
            {.imageView = nhdr_view,
             .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
             .loadOp = vk::AttachmentLoadOp::eDontCare,
             .storeOp = vk::AttachmentStoreOp::eStore},
            {.imageView = phud_view,
             .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
             .loadOp = vk::AttachmentLoadOp::eDontCare,
             .storeOp = vk::AttachmentStoreOp::eStore},
        }};
        if (fuse_postfx) {
            const vk::DescriptorImageInfo vel_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_v_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo tm_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = mb_tm_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo depth_in_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = depth_view,
                .imageLayout = depth_read_layout,
            };
            const vk::DescriptorImageInfo bok_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_bok_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo coc_read_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = d_coc_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorBufferInfo dof_ubo_info{
                .buffer = ubo_buffer,
                .offset = dof_ubo_offset,
                .range = sizeof(DofUbo),
            };
            const std::array<vk::WriteDescriptorSet, 12> fused_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &hdr_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &lut_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer,
                 .pBufferInfo = &exp_info},
                {.dstBinding = 4,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &ubo_info},
                {.dstBinding = 5,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &bloom_info},
                {.dstBinding = 6,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &vel_read_info},
                {.dstBinding = 7,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &tm_read_info},
                {.dstBinding = 8,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &depth_in_info},
                {.dstBinding = 9,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &bok_read_info},
                {.dstBinding = 10,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &coc_read_info},
                {.dstBinding = 11,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &dof_ubo_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, active_tm_pipe);
            cmdbuf.setViewport(0, vk::Viewport{0.0f, 0.0f, float(final_out_extent.width),
                                               float(final_out_extent.height), 0.0f, 1.0f});
            cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, final_out_extent});
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, tm_fused_layout, 0,
                                        fused_writes);
            cmdbuf.pushConstants(tm_fused_layout, vk::ShaderStageFlagBits::eFragment, 0,
                                 sizeof(FusedPostPush), &fused_pc);
        } else {
            const std::array<vk::WriteDescriptorSet, 6> tm_writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &hdr_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &lut_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampler,
                 .pImageInfo = &samp_info},
                {.dstBinding = 3,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer,
                 .pBufferInfo = &exp_info},
                {.dstBinding = 4,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eUniformBuffer,
                 .pBufferInfo = &ubo_info},
                {.dstBinding = 5,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &bloom_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, active_tm_pipe);
            cmdbuf.setViewport(0, vk::Viewport{0.0f, 0.0f, float(final_out_extent.width),
                                               float(final_out_extent.height), 0.0f, 1.0f});
            cmdbuf.setScissor(0, vk::Rect2D{{0, 0}, final_out_extent});
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, tm_layout, 0, tm_writes);
        }
        cmdbuf.beginRendering({
            .renderArea = {{0, 0}, final_out_extent},
            .layerCount = 1,
            .colorAttachmentCount = native_hdr_active ? 3u : 1u,
            .pColorAttachments = color_atts.data(),
        });
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
        if (native_hdr_active) {
            const std::array<vk::ImageMemoryBarrier2, 2> hdr_to_read{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                 .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                                 vk::PipelineStageFlagBits2::eComputeShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = nhdr_img,
                 .subresourceRange = one_range},
                {.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                 .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                 .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                 .image = phud_img,
                 .subresourceRange = one_range},
            }};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(hdr_to_read.size()),
                                     .pImageMemoryBarriers = hdr_to_read.data()});
        }
        if (use_ui_target && final_out_ui_img) {
            const vk::ImageMemoryBarrier2 ui_ready{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite |
                                 vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = final_out_ui_img,
                .subresourceRange = one_range,
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ui_ready});
        }
    });

    if (native_hdr_active) {
        std::scoped_lock lock{native_hdr_mutex};
        pending_native_hdr = {
            .hdr_view = *native_hdr_view,
            .pre_hud_view = *pre_hud_sdr_view,
            .extent = final_out_extent,
            .pre_hud_extent = final_out_extent,
            .valid = true,
            .had_3d_scene = true,
            .pre_hud_post_processed = false,
            .bgra_export = bgra_export,
        };
        pending_native_hdr_fast.store(true, std::memory_order_relaxed);
    } else {
        // Record that a live 3D frame rendered so Presenter never misclassifies gameplay as a
        // paper-white title/loading screen (`hdr == 4`) if hdr_native is toggled off.
        pending_native_hdr_fast.store(false, std::memory_order_relaxed);
        std::scoped_lock lock{native_hdr_mutex};
        pending_native_hdr = {.had_3d_scene = true};
    }

    out_image.gpu_write_tick = scheduler.CurrentTick();
    if (upscaler && !use_ui_target) {
        upscaler->OnColorTarget(out_id);
    }
    scheduler.BumpDescriptorStateEpoch();
    scheduler.BumpPushConstantsEpoch();
    // Binding `active_tm_pipe` (only Viewport/Scissor dynamic) disturbs all other graphics
    // dynamic states (including stencilTestEnable/stencilOp/stencilRef/compareMask/writeMask)
    // in the same command buffer per Vulkan 1.3 spec Section 10.1 — on AMD (amdvlk), skipping
    // Invalidate() left hardware DB_STENCILREFMASK clobbered to 0 when no async-bloom Flush()
    // ran (Off/FXAA/SMAA), making Scaleform HUD icon stencil masks always-pass (refs #18).
    if (BbDrawBisect::g_frame_pass_dump_active.load(std::memory_order_relaxed)) [[unlikely]] {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "out=%ux%u fused=%d hdr=%d ui_tgt=%d dof=%d mb=%d flags=0x%x src_va=0x%llx dst_va=0x%llx",
                      final_out_extent.width, final_out_extent.height, fuse_postfx ? 1 : 0,
                      native_hdr_active ? 1 : 0, use_ui_target ? 1 : 0, dof_active ? 1 : 0,
                      mb_active ? 1 : 0, args.flags,
                      static_cast<unsigned long long>(hdr_sharp.Address()),
                      static_cast<unsigned long long>(col_buf.Address()));
        BbDrawBisect::RecordFramePassEvent("NATIVE_POSTFX", buf);
    }
    scheduler.GetDynamicState().Invalidate();
    return true;
}

} // namespace Vulkan

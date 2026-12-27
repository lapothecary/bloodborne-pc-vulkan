// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Full-Resolution Compute Ambient Occlusion (VBAO / XeGTAO).
#include "render/vk_native_ao.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "bbgpu/shaders/native_ao_denoise_p1_comp.h"
#include "bbgpu/shaders/native_ao_denoise_p2_comp.h"
#include "bbgpu/shaders/native_ao_main_vbao_comp.h"
#include "bbgpu/shaders/native_ao_main_xegtao_comp.h"
#include "bbgpu/shaders/native_ao_prefilter_comp.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_settings.h"
#include "textures/image_view.h"
#include "textures/texture_cache.h"
#include "upscale/vk_scene_resolution.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

struct AoPrefilterPush {
    u32 mip0_w, mip0_h;
    u32 mip1_w, mip1_h;
    u32 mip2_w, mip2_h;
    u32 mip3_w, mip3_h;
    u32 mip4_w, mip4_h;
    u32 gen_mips;
    u32 pad0;
    float p2_z, p2_w, p3_z, p3_w;
};
static_assert(sizeof(AoPrefilterPush) == 64u);
static_assert(offsetof(AoPrefilterPush, p2_z) == 48u);

struct AoMainPush {
    u32 full_w, full_h;
    float inv_full_w, inv_full_h;
    float unproj_xy[4]; // (A_x, B_x, A_y, B_y)
    float norm_row0[4]; // (m0.xyz, world_radius_scale)
    float norm_row1[4]; // (m1.xyz, px_radius_min)
    float norm_row2[4]; // (m2.xyz, px_radius_max)
    float ao_params[4]; // (r_scale_full, thickness_ratio, power, max_mip_f)
    float mb_params[4]; // (multi_bounce_albedo, pad, pad, pad)
};
static_assert(sizeof(AoMainPush) == 112u);

struct AoDenoisePush {
    u32 full_w, full_h;
    float ao_scale;
    float ao_bias;
    u32 pass_flags;
    u32 pad0, pad1, pad2;
};
static_assert(sizeof(AoDenoisePush) == 32u);

bool ComputeAffineUnprojectXY(const NativeAoSceneParams& s, float out_ab[4]) noexcept {
    auto unproj = [&](float ndc_x, float ndc_y, float d, float& vx, float& vy, float& vz) -> bool {
        const float w = s.p3[0] * ndc_x + s.p3[1] * ndc_y + s.p3[2] * d + s.p3[3];
        if (!std::isfinite(w) || std::fabs(w) < 1e-8f) {
            return false;
        }
        const float inv_w = 1.0f / w;
        vx = (s.p0[0] * ndc_x + s.p0[1] * ndc_y + s.p0[2] * d + s.p0[3]) * inv_w;
        vy = (s.p1[0] * ndc_x + s.p1[1] * ndc_y + s.p1[2] * d + s.p1[3]) * inv_w;
        vz = (s.p2[0] * ndc_x + s.p2[1] * ndc_y + s.p2[2] * d + s.p2[3]) * inv_w;
        return std::isfinite(vx) && std::isfinite(vy) && std::isfinite(vz) && vz > 1e-4f;
    };
    float x0, y0, z0, x1, y1, z1, x2, y2, z2;
    if (!unproj(0.0f, 0.0f, 0.5f, x0, y0, z0) || !unproj(1.0f, 0.0f, 0.5f, x1, y1, z1) ||
        !unproj(0.0f, 1.0f, 0.5f, x2, y2, z2)) {
        return false;
    }
    if (std::fabs(s.p2[0]) + std::fabs(s.p2[1]) + std::fabs(s.p3[0]) + std::fabs(s.p3[1]) > 1e-3f) {
        return false;
    }
    const float bx = x0 / z0;
    const float by = y0 / z0;
    const float ax = (x1 / z1) - bx;
    const float ay = (y2 / z2) - by;
    if (!std::isfinite(ax) || !std::isfinite(bx) || !std::isfinite(ay) || !std::isfinite(by) ||
        std::fabs(ax) < 1e-4f || std::fabs(ay) < 1e-4f) {
        return false;
    }
    out_ab[0] = ax;
    out_ab[1] = bx;
    out_ab[2] = ay;
    out_ab[3] = by;
    return true;
}

const char* AlgoDisplayName(NativeAo::Algorithm algo) noexcept {
    switch (algo) {
    case NativeAo::Algorithm::Vbao:
        return "VBAO";
    case NativeAo::Algorithm::XeGtao:
        return "XeGTAO";
    default:
        return "Disabled";
    }
}

} // namespace

NativeAo::NativeAo(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                   VideoCore::TextureCache& texture_cache_, PipelineCache* pipeline_cache_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      texture_cache{texture_cache_}, pipeline_cache{pipeline_cache_} {}

NativeAo::~NativeAo() = default;

void NativeAo::PrewarmPipelines() {
    (void)EnsureInit();
}

bool NativeAo::EnsureInit() {
    if (initialized) {
        return true;
    }
    if (init_failed) {
        return false;
    }
    const vk::Device dev = instance.GetDevice();

    point_clamp_sampler = Check<"native ao point sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 16.0f,
    }));

    const vk::PipelineCache vk_cache =
        pipeline_cache ? pipeline_cache->GetVkPipelineCache() : vk::PipelineCache{};
    auto make_cs_pipe = [&](std::span<const u32> spv, vk::PipelineLayout layout,
                            const char* name) -> vk::UniquePipeline {
        const vk::ShaderModule mod = CompileSPV(spv, dev);
        ASSERT_MSG(mod, "{} failed to compile", name);
        auto pipe = Check<"native ao cs pipeline">(dev.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                    .module = mod,
                                    .pName = "main"},
                          .layout = layout,
                      }));
        SetObjectName(dev, *pipe, name);
        dev.destroyShaderModule(mod);
        if (pipeline_cache) {
            pipeline_cache->NoteExternalPipelineCompiled();
        }
        return pipe;
    };

    // 1. Depth Prefilter (native_ao_prefilter.comp)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 6> bindings{{
            {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        prefilter_ds_layout = Check<"native ao prefilter dsl">(dev.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(AoPrefilterPush),
        };
        const vk::DescriptorSetLayout dsl = *prefilter_ds_layout;
        prefilter_layout = Check<"native ao prefilter pipe layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        prefilter_pipeline =
            make_cs_pipe(NATIVE_AO_PREFILTER_COMP, *prefilter_layout, "native_ao_prefilter.comp");
    }

    // 2. Main Full-Res AO (VBAO & XeGTAO)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
            {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eSampler,      1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        main_ds_layout = Check<"native ao main dsl">(dev.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(AoMainPush),
        };
        const vk::DescriptorSetLayout dsl = *main_ds_layout;
        main_layout = Check<"native ao main pipe layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        main_vbao_pipeline =
            make_cs_pipe(NATIVE_AO_MAIN_VBAO_COMP, *main_layout, "native_ao_main_vbao.comp");
        main_xegtao_pipeline =
            make_cs_pipe(NATIVE_AO_MAIN_XEGTAO_COMP, *main_layout, "native_ao_main_xegtao.comp");
    }

    // 3. Compact Normal + Tangent-Plane Depth LDS Denoiser (Pass 1 R16F & Pass 2 R8Unorm)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
            {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        denoise_ds_layout = Check<"native ao denoise dsl">(dev.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(AoDenoisePush),
        };
        const vk::DescriptorSetLayout dsl = *denoise_ds_layout;
        denoise_layout = Check<"native ao denoise pipe layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        denoise_pass1_pipeline = make_cs_pipe(NATIVE_AO_DENOISE_P1_COMP, *denoise_layout,
                                              "native_ao_denoise_p1.comp");
        denoise_pass2_pipeline = make_cs_pipe(NATIVE_AO_DENOISE_P2_COMP, *denoise_layout,
                                              "native_ao_denoise_p2.comp");
    }

    initialized = true;
    return true;
}

bool NativeAo::EnsureTargets(u32 full_w, u32 full_h) {
    if (full_w < 32u || full_h < 32u) {
        return false;
    }
    if (bool(vk::Image(depth_pyramid)) && bool(vk::Image(ao_raw_img)) &&
        bool(vk::Image(ao_ping_img)) && allocated_w == full_w && allocated_h == full_h) {
        return true;
    }

    if (bool(vk::Image(depth_pyramid)) || bool(vk::Image(ao_raw_img))) {
        scheduler.Finish();
    }

    const vk::Device dev = instance.GetDevice();
    const VmaAllocator allocator = instance.GetAllocator();

    u32 mips = 1u;
    u32 mw = full_w;
    u32 mh = full_h;
    while (mips < kPyramidMips && (mw > 1u || mh > 1u)) {
        mw = std::max(1u, mw >> 1u);
        mh = std::max(1u, mh >> 1u);
        ++mips;
    }
    allocated_mips = mips;

    for (auto& v : depth_mip_views) {
        v.reset();
    }
    depth_pyramid_full_view.reset();
    ao_raw_view.reset();
    ao_ping_view.reset();

    depth_pyramid = VideoCore::HostImage{dev, allocator};
    depth_pyramid.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR32Sfloat,
        .extent = {full_w, full_h, 1u},
        .mipLevels = mips,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(dev, vk::Image(depth_pyramid), "NativeAo::depth_pyramid_r32f");
    depth_pyramid_full_view = Check<"native ao depth full view">(dev.createImageViewUnique({
        .image = vk::Image(depth_pyramid),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR32Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, mips, 0u, 1u},
    }));
    for (u32 m = 0u; m < kPyramidMips; ++m) {
        const u32 cl_m = std::min(m, mips - 1u);
        depth_mip_extents[m] =
            vk::Extent2D{std::max(1u, full_w >> cl_m), std::max(1u, full_h >> cl_m)};
        depth_mip_views[m] = Check<"native ao depth mip view">(dev.createImageViewUnique({
            .image = vk::Image(depth_pyramid),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, cl_m, 1u, 0u, 1u},
        }));
    }

    const vk::ImageCreateInfo ao_ci{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16Sfloat,
        .extent = {full_w, full_h, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    ao_raw_img = VideoCore::HostImage{dev, allocator};
    ao_raw_img.Create(ao_ci);
    SetObjectName(dev, vk::Image(ao_raw_img), "NativeAo::ao_raw_r16f");
    ao_raw_view = Check<"native ao raw view">(dev.createImageViewUnique({
        .image = vk::Image(ao_raw_img),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));

    ao_ping_img = VideoCore::HostImage{dev, allocator};
    ao_ping_img.Create(ao_ci);
    SetObjectName(dev, vk::Image(ao_ping_img), "NativeAo::ao_ping_r16f");
    ao_ping_view = Check<"native ao ping view">(dev.createImageViewUnique({
        .image = vk::Image(ao_ping_img),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));

    allocated_w = full_w;
    allocated_h = full_h;
    return true;
}

void NativeAo::ReleaseDisabledTargets() {
    if (!bool(vk::Image(depth_pyramid)) && !bool(vk::Image(ao_raw_img))) {
        return;
    }
    scheduler.Finish();
    for (auto& v : depth_mip_views) {
        v.reset();
    }
    depth_pyramid_full_view.reset();
    depth_pyramid = VideoCore::HostImage{};
    ao_raw_view.reset();
    ao_raw_img = VideoCore::HostImage{};
    ao_ping_view.reset();
    ao_ping_img = VideoCore::HostImage{};
    allocated_w = 0u;
    allocated_h = 0u;
    allocated_mips = 0u;
    scene_params.valid = false;
    last_logged_algo = -1;
    last_logged_w = 0u;
    last_logged_h = 0u;
}

bool NativeAo::CaptureSceneParams(const u8* ssbo1_ptr, u32 ssbo1_size_bytes,
                                  VideoCore::ImageId normal_id, u64 normal_uid,
                                  vk::ImageView normal_view) {
    if (!ssbo1_ptr || ssbo1_size_bytes < 44u * sizeof(float)) {
        return false;
    }
    float f[44];
    std::memcpy(f, ssbo1_ptr, sizeof(f));
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(f[i])) {
            return false;
        }
    }
    NativeAoSceneParams next{};
    std::memcpy(next.p0.data(), &f[0], 16u);
    std::memcpy(next.p1.data(), &f[4], 16u);
    std::memcpy(next.p2.data(), &f[8], 16u);
    std::memcpy(next.p3.data(), &f[12], 16u);
    next.m0 = {f[20], f[21], f[22]};
    next.m1 = {f[24], f[25], f[26]};
    next.m2 = {f[28], f[29], f[30]};
    next.ao_scale = std::isfinite(f[36]) ? f[36] : 1.0f;
    next.ao_bias = std::isfinite(f[37]) ? f[37] : 0.0f;
    next.r_scale_half = std::isfinite(f[40]) && f[40] > 0.0f ? f[40] : 40.0f;
    next.r_min_half = std::isfinite(f[41]) && f[41] > 0.0f ? f[41] : 4.0f;
    next.r_max_half = std::isfinite(f[42]) && f[42] > 0.0f ? f[42] : 48.0f;
    next.normal_id = normal_id;
    next.normal_uid = normal_uid;
    next.normal_view = normal_view;

    float test_ab[4];
    if (!ComputeAffineUnprojectXY(next, test_ab)) {
        return false;
    }
    next.valid = true;
    scene_params = next;
    return true;
}

bool NativeAo::TryDispatch(Algorithm algo, VideoCore::ImageId depth_id, vk::ImageView depth_view,
                           VideoCore::ImageId dst_id, u32 dst_mip, u32 dst_layer,
                           VideoCore::ImageId fallback_normal_id, u64 fallback_normal_uid,
                           vk::ImageView fallback_normal_view) {
    if (algo == Algorithm::Disabled || !scene_params.valid || !depth_id || !depth_view || !dst_id) {
        return false;
    }
    if (BbSettings::Get().dbg_bisect_skip_native_ao.load(std::memory_order_relaxed)) [[unlikely]] {
        return false;
    }
    if (!EnsureInit()) {
        return false;
    }

    auto& depth_img = texture_cache.GetImage(depth_id);
    auto& dst_img = texture_cache.GetImage(dst_id);

    if (dst_img.info.pixel_format != vk::Format::eR8Unorm || dst_img.info.num_samples != 1u ||
        dst_img.info.props.is_depth || dst_img.info.props.is_block ||
        !(dst_img.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        return false;
    }
    if (depth_img.info.num_samples != 1u) {
        return false;
    }

    VideoCore::Image* nrm_img = nullptr;
    vk::ImageView bound_nrm_view{};
    if (scene_params.normal_id) {
        nrm_img = texture_cache.TryGetImage(scene_params.normal_id, scene_params.normal_uid);
        if (nrm_img) {
            bound_nrm_view = scene_params.normal_view;
        }
    }
    if (!nrm_img && fallback_normal_id) {
        nrm_img = texture_cache.TryGetImage(fallback_normal_id, fallback_normal_uid);
        if (nrm_img) {
            bound_nrm_view = fallback_normal_view;
        }
    }
    if (!nrm_img || nrm_img->info.props.is_depth || nrm_img->info.num_samples != 1u) {
        return false;
    }

    dst_mip = std::min(dst_mip, dst_img.info.resources.levels - 1u);
    dst_layer = std::min(dst_layer, dst_img.info.resources.layers - 1u);
    const u32 native_w = std::max(1u, dst_img.info.size.width >> dst_mip);
    const u32 native_h = std::max(1u, dst_img.info.size.height >> dst_mip);
    if (native_w < 32u || native_h < 32u) {
        return false;
    }

    bool depth_is_proxy =
        runtime.scene_targets && runtime.scene_targets->OwnsView(depth_img.image_uid, depth_view);
    bool dst_is_proxy = false;
    u32 full_w = native_w;
    u32 full_h = native_h;
    if (runtime.scene_targets) {
        const auto proxy_sz = runtime.scene_targets->ProxySize(dst_img, dst_mip);
        const bool dst_has_storage =
            dst_img.backing &&
            bool(dst_img.backing->image.image_ci.usage & vk::ImageUsageFlagBits::eStorage);
        if (ShouldUseProxyTarget(runtime.scene_targets->Reduced(),
                                 runtime.scene_targets->Eligible(dst_img), dst_layer,
                                 dst_has_storage, proxy_sz.width, proxy_sz.height)) {
            dst_is_proxy = true;
            full_w = proxy_sz.width;
            full_h = proxy_sz.height;
        }
    }

    float unproj_ab[4];
    if (!ComputeAffineUnprojectXY(scene_params, unproj_ab)) {
        return false;
    }
    if (!EnsureTargets(full_w, full_h)) {
        return false;
    }

    const VideoCore::SubresourceRange dst_range{
        .base = {.level = dst_mip, .layer = dst_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    VideoCore::ImageViewInfo dst_view_info{};
    dst_view_info.type = Gcn::ImageType::Color2D;
    dst_view_info.format = vk::Format::eR8Unorm;
    dst_view_info.range = dst_range;
    dst_view_info.is_storage = true;

    vk::ImageView nrm_view = bound_nrm_view;
    if (!nrm_view) {
        VideoCore::ImageViewInfo nrm_view_info{};
        nrm_view_info.type = Gcn::ImageType::Color2D;
        nrm_view_info.format = nrm_img->info.pixel_format;
        nrm_view_info.range = VideoCore::SubresourceRange{
            .base = {.level = 0u, .layer = 0u},
            .extent = {.levels = 1u, .layers = 1u},
        };
        nrm_view_info.is_storage = false;
        nrm_view = *nrm_img->FindView(nrm_view_info).image_view;
    }
    if (!nrm_view) {
        return false;
    }

    // End any active graphics renderpass before proxy transitions/barriers/dispatches.
    scheduler.EndRendering();

    // Proactively prefer existing reduced proxies for depth & normal whenever current (never
    // triggering a native resolve), while falling back gracefully to native views if a prior pass
    // transiently resolved depth (`native_ao_prefilter.comp` rescales `src_sz != mip0_size`).
    if (dst_is_proxy && !depth_is_proxy && runtime.scene_targets->ProxyCurrent(depth_img, 0u, 1u)) {
        VideoCore::ImageViewInfo d_vi{};
        d_vi.type = Gcn::ImageType::Color2D;
        d_vi.format =
            depth_img.info.props.is_depth ? vk::Format::eD32Sfloat : depth_img.info.pixel_format;
        d_vi.range = VideoCore::SubresourceRange{
            .base = {.level = 0u, .layer = 0u},
            .extent = {.levels = 1u, .layers = 1u},
        };
        d_vi.is_storage = false;
        if (const auto d_proxy = runtime.scene_targets->SampleProxy(depth_img, d_vi);
            d_proxy && d_proxy->view) {
            depth_view = d_proxy->view;
            depth_is_proxy = true;
        }
    }

    bool nrm_is_proxy =
        runtime.scene_targets && runtime.scene_targets->OwnsView(nrm_img->image_uid, nrm_view);
    if (dst_is_proxy && !nrm_is_proxy && runtime.scene_targets->ProxyCurrent(*nrm_img, 0u, 1u)) {
        VideoCore::ImageViewInfo n_vi{};
        n_vi.type = Gcn::ImageType::Color2D;
        n_vi.format = nrm_img->info.pixel_format;
        n_vi.range = VideoCore::SubresourceRange{
            .base = {.level = 0u, .layer = 0u},
            .extent = {.levels = 1u, .layers = 1u},
        };
        n_vi.is_storage = false;
        if (const auto n_proxy = runtime.scene_targets->SampleProxy(*nrm_img, n_vi);
            n_proxy && n_proxy->view) {
            nrm_view = n_proxy->view;
            nrm_is_proxy = true;
        }
    }

    vk::ImageView dst_view{};
    if (dst_is_proxy) {
        const auto dp = runtime.scene_targets->StorageWrite(dst_id, dst_view_info);
        dst_view = dp.view;
    } else {
        dst_view = *dst_img.FindView(dst_view_info).image_view;
    }
    if (!dst_view) {
        return false;
    }

    const vk::ImageLayout depth_layout =
        depth_is_proxy
            ? runtime.scene_targets->PrepareSample(depth_img, 0u)
            : (depth_img.info.props.is_depth ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                             : vk::ImageLayout::eShaderReadOnlyOptimal);
    const VideoCore::SubresourceRange depth_range{
        .base = {.level = 0u, .layer = 0u},
        .extent = {.levels = 1u, .layers = 1u},
    };
    const VideoCore::SubresourceRange nrm_range{
        .base = {.level = 0u, .layer = 0u},
        .extent = {.levels = 1u, .layers = 1u},
    };
    if (!depth_is_proxy) {
        runtime.Transit(&depth_img, depth_layout, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead, depth_range);
    }
    if (nrm_is_proxy) {
        (void)runtime.scene_targets->PrepareSample(*nrm_img, 0u);
    } else {
        runtime.Transit(nrm_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead, nrm_range);
    }
    if (!dst_is_proxy) {
        runtime.Transit(&dst_img, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderWrite, dst_range);
    }
    runtime.FlushBarriers();

    // -------------------------------------------------------------------------
    // Stage 1: Depth Pyramid Prefilter + Full-Res AO Main Generation
    // -------------------------------------------------------------------------
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ssao_GenReproj);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A71A000ULL, full_w, full_h, static_cast<u32>(algo)),
                   [algo, full_w, full_h] {
                       return std::string{"NativeAo: Prefilter + "} + AlgoDisplayName(algo) + " " +
                              std::to_string(full_w) + "x" + std::to_string(full_h) +
                              " [VULKAN-NATIVE]";
                   });
    }

    AoPrefilterPush pf_pc{};
    pf_pc.mip0_w = depth_mip_extents[0].width;
    pf_pc.mip0_h = depth_mip_extents[0].height;
    pf_pc.mip1_w = depth_mip_extents[1].width;
    pf_pc.mip1_h = depth_mip_extents[1].height;
    pf_pc.mip2_w = depth_mip_extents[2].width;
    pf_pc.mip2_h = depth_mip_extents[2].height;
    pf_pc.mip3_w = depth_mip_extents[3].width;
    pf_pc.mip3_h = depth_mip_extents[3].height;
    pf_pc.mip4_w = depth_mip_extents[4].width;
    pf_pc.mip4_h = depth_mip_extents[4].height;
    pf_pc.gen_mips = allocated_mips;
    pf_pc.p2_z = scene_params.p2[2];
    pf_pc.p2_w = scene_params.p2[3];
    pf_pc.p3_z = scene_params.p3[2];
    pf_pc.p3_w = scene_params.p3[3];

    AoMainPush main_pc{};
    main_pc.full_w = full_w;
    main_pc.full_h = full_h;
    main_pc.inv_full_w = 1.0f / static_cast<float>(full_w);
    main_pc.inv_full_h = 1.0f / static_cast<float>(full_h);
    std::memcpy(main_pc.unproj_xy, unproj_ab, sizeof(unproj_ab));
    main_pc.norm_row0[0] = scene_params.m0[0];
    main_pc.norm_row0[1] = scene_params.m0[1];
    main_pc.norm_row0[2] = scene_params.m0[2];
    main_pc.norm_row0[3] = 1.0f;
    main_pc.norm_row1[0] = scene_params.m1[0];
    main_pc.norm_row1[1] = scene_params.m1[1];
    main_pc.norm_row1[2] = scene_params.m1[2];
    // Keep screen-UV AO radius identical across native (px_scale == 1.0) and DLSS/FSR proxy res.
    const float px_scale = static_cast<float>(full_h) / static_cast<float>(native_h);
    const float r_scale_full = scene_params.r_scale_half * 2.5f * px_scale;
    const float px_min = std::clamp(scene_params.r_min_half * 2.0f, 16.0f, 32.0f) * px_scale;
    const float px_max = std::clamp(scene_params.r_max_half * 3.0f, 220.0f, 290.0f) * px_scale;
    main_pc.norm_row1[3] = px_min;
    main_pc.norm_row2[0] = scene_params.m2[0];
    main_pc.norm_row2[1] = scene_params.m2[1];
    main_pc.norm_row2[2] = scene_params.m2[2];
    main_pc.norm_row2[3] = px_max;
    main_pc.ao_params[0] = r_scale_full;
    // Calibrated finite thickness (0.36 * world_rad -> 20-58 cm) preserves natural hood shading
    // without background wall halos; Multi-Bounce AO (albedo 0.28) preserves Bloodborne's mood.
    main_pc.ao_params[1] = 0.36f;
    main_pc.ao_params[2] = (algo == Algorithm::XeGtao) ? 1.32f : 1.48f;
    main_pc.ao_params[3] = static_cast<float>(allocated_mips > 0u ? allocated_mips - 1u : 0u);
    main_pc.mb_params[0] = 0.28f;

    const vk::Pipeline main_pipe =
        (algo == Algorithm::XeGtao) ? *main_xegtao_pipeline : *main_vbao_pipeline;

    std::array<vk::ImageView, kPyramidMips> mip_views{};
    for (u32 m = 0u; m < kPyramidMips; ++m) {
        mip_views[m] = *depth_mip_views[m];
    }

    const vk::Image pyr_handle = vk::Image(depth_pyramid);
    const vk::Image raw_handle = vk::Image(ao_raw_img);
    const vk::Image ping_handle = vk::Image(ao_ping_img);
    const vk::ImageView pyr_full_v = *depth_pyramid_full_view;
    const vk::ImageView raw_v = *ao_raw_view;
    const vk::ImageView ping_v = *ao_ping_view;
    const vk::Sampler samp = *point_clamp_sampler;
    const u32 mip_cnt = allocated_mips;

    scheduler.Record([pf_pipe = *prefilter_pipeline, pf_layout = *prefilter_layout, pf_pc,
                      main_pipe, m_layout = *main_layout, main_pc, depth_view, depth_layout,
                      nrm_view, pyr_handle, pyr_full_v, mip_views, mip_cnt, raw_handle, raw_v, samp,
                      full_w, full_h](vk::CommandBuffer cmdbuf) {
        const std::array<vk::ImageMemoryBarrier2, 2> pre_barriers{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = pyr_handle,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, mip_cnt, 0u, 1u},
            },
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = raw_handle,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            },
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(pre_barriers.size()),
            .pImageMemoryBarriers = pre_barriers.data(),
        });

        // 1a. Depth pyramid SPD (16x16 WG covering 32x32 full-res pixels).
        const vk::DescriptorImageInfo d_info{
            .imageView = depth_view,
            .imageLayout = depth_layout,
        };
        std::array<vk::DescriptorImageInfo, kPyramidMips> mip_infos{};
        for (u32 m = 0u; m < kPyramidMips; ++m) {
            mip_infos[m] = {.imageView = mip_views[m], .imageLayout = vk::ImageLayout::eGeneral};
        }
        const std::array<vk::WriteDescriptorSet, 6> pf_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &d_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mip_infos[0]},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mip_infos[1]},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mip_infos[2]},
            {.dstBinding = 4, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mip_infos[3]},
            {.dstBinding = 5, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &mip_infos[4]},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pf_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pf_layout, 0, pf_writes);
        cmdbuf.pushConstants(pf_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pf_pc), &pf_pc);
        cmdbuf.dispatch((full_w + 31u) / 32u, (full_h + 31u) / 32u, 1u);

        const vk::ImageMemoryBarrier2 pyr_ready{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = pyr_handle,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, mip_cnt, 0u, 1u},
        };
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &pyr_ready,
        });

        // 1b. Main Full-Res AO compute pass (8x8 WG).
        const vk::DescriptorImageInfo pyr_info{
            .imageView = pyr_full_v,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const vk::DescriptorImageInfo samp_info{.sampler = samp};
        const vk::DescriptorImageInfo nrm_info{
            .imageView = nrm_view,
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const vk::DescriptorImageInfo raw_out_info{
            .imageView = raw_v,
            .imageLayout = vk::ImageLayout::eGeneral,
        };
        const std::array<vk::WriteDescriptorSet, 4> m_writes{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &pyr_info},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler,      .pImageInfo = &samp_info},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_info},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &raw_out_info},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, main_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, m_layout, 0, m_writes);
        cmdbuf.pushConstants(m_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(main_pc),
                             &main_pc);
        cmdbuf.dispatch((full_w + 7u) / 8u, (full_h + 7u) / 8u, 1u);
    });

    // -------------------------------------------------------------------------
    // Stage 2: 2-Pass Compact Normal + Tangent-Plane Depth LDS Denoise
    // -------------------------------------------------------------------------
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ssao_BilateralBlur);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(MakeGpuProfilerResKey(0x9A71A010ULL, full_w, full_h), [full_w, full_h] {
            return std::string{"NativeAo: 2-Pass Normal+Depth LDS Denoise "} +
                   std::to_string(full_w) + "x" + std::to_string(full_h) + " [VULKAN-NATIVE]";
        });
    }

    const AoDenoisePush d1_pc{
        .full_w = full_w,
        .full_h = full_h,
        .ao_scale = scene_params.ao_scale,
        .ao_bias = scene_params.ao_bias,
        .pass_flags = 0u,
    };
    const AoDenoisePush d2_pc{
        .full_w = full_w,
        .full_h = full_h,
        .ao_scale = scene_params.ao_scale,
        .ao_bias = scene_params.ao_bias,
        .pass_flags = 1u,
    };

    scheduler.Record([d1_pipe = *denoise_pass1_pipeline, d2_pipe = *denoise_pass2_pipeline,
                      d_layout = *denoise_layout, d1_pc, d2_pc, raw_handle, raw_v, ping_handle,
                      ping_v, pyr_mip0_v = mip_views[0], nrm_view, dst_view, full_w,
                      full_h](vk::CommandBuffer cmdbuf) {
        const std::array<vk::ImageMemoryBarrier2, 2> b1{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = raw_handle,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            },
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = ping_handle,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            },
        }};
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = u32(b1.size()),
            .pImageMemoryBarriers = b1.data(),
        });

        const vk::DescriptorImageInfo raw_in{
            .imageView = raw_v, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo z0_in{
            .imageView = pyr_mip0_v, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo nrm_in{
            .imageView = nrm_view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo ping_out{
            .imageView = ping_v, .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 4> w1{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &raw_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &z0_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_in},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &ping_out},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, d1_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, d_layout, 0, w1);
        cmdbuf.pushConstants(d_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(d1_pc), &d1_pc);
        cmdbuf.dispatch((full_w + 15u) / 16u, (full_h + 15u) / 16u, 1u);

        const vk::ImageMemoryBarrier2 b2{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = ping_handle,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        };
        cmdbuf.pipelineBarrier2({
            .imageMemoryBarrierCount = 1u,
            .pImageMemoryBarriers = &b2,
        });

        const vk::DescriptorImageInfo ping_in{
            .imageView = ping_v, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo dst_out{
            .imageView = dst_view, .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 4> w2{{
            {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ping_in},
            {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &z0_in},
            {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_in},
            {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &dst_out},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, d2_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, d_layout, 0, w2);
        cmdbuf.pushConstants(d_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(d2_pc), &d2_pc);
        cmdbuf.dispatch((full_w + 15u) / 16u, (full_h + 15u) / 16u, 1u);
    });

    // Vulkan 1.3 §14.2.7: eCompute push constants disturb shared graphics push-constant banks.
    scheduler.BumpPushConstantsEpoch();
    dst_img.gpu_write_tick = scheduler.CurrentTick();

    if (last_logged_algo != int(algo) || last_logged_w != full_w || last_logged_h != full_h) {
        last_logged_algo = int(algo);
        last_logged_w = full_w;
        last_logged_h = full_h;
        std::printf("[NativeAo] Active: %s (%ux%u%s, depth_proxy=%d nrm_proxy=%d, %u-mip R32F, "
                    "nrm %ux%u fmt=%d, ao_s=%.2f ao_b=%.2f r_half=(%.1f,%.1f,%.1f))\n",
                    AlgoDisplayName(algo), full_w, full_h, dst_is_proxy ? " proxy" : "",
                    depth_is_proxy ? 1 : 0, nrm_is_proxy ? 1 : 0, allocated_mips,
                    nrm_img->info.size.width, nrm_img->info.size.height,
                    int(nrm_img->info.pixel_format), scene_params.ao_scale, scene_params.ao_bias,
                    scene_params.r_scale_half, scene_params.r_min_half, scene_params.r_max_half);
    }

    return true;
}

} // namespace Vulkan

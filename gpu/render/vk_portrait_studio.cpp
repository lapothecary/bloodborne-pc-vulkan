// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_portrait_studio.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "bbgpu/shaders/camera_motion_comp.h"
#include "bbgpu/shaders/portrait_studio_aa_comp.h"
#include "bbgpu/shaders/portrait_studio_alpha_merge_comp.h"
#include "bbgpu/shaders/portrait_studio_mip_comp.h"
#include "bbgpu/shaders/portrait_studio_ssaa_accum_comp.h"
#include "bbgpu/shaders/portrait_studio_taa_comp.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "render/presenter.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "textures/texture_cache.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"

namespace Vulkan {
namespace {

struct AaPushConstants {
    float rcp_w;
    float rcp_h;
    float width;
    float height;
    float mode;
    float sharpness;
    float subpix;
    float edge_thresh;
};
static_assert(sizeof(AaPushConstants) == 32);

struct MipPushConstants {
    s32 src_w;
    s32 src_h;
    s32 dst_w;
    s32 dst_h;
};
static_assert(sizeof(MipPushConstants) == 16);

struct CameraMotionPush {
    std::array<float, 12> reproject;
    std::array<float, 4> proj;
    std::array<float, 4> prev_proj;
    std::array<float, 2> size;
    std::array<float, 2> jitter;
    std::array<float, 2> previous_jitter;
    u32 mode;
};
static_assert(sizeof(CameraMotionPush) == 108);

struct TaaPushConstants {
    std::array<float, 2> size;
    std::array<float, 2> jitter;
    u32 reset_history;
    float blend_min;
    float blend_max;
    float pad0;
};
static_assert(sizeof(TaaPushConstants) == 32);

struct AlphaMergePushConstants {
    std::array<float, 4> metrics;     // 1/w, 1/h, w, h
    std::array<float, 4> params;      // sharpness, subpix, alpha_edge_thresh, alpha_blend
    std::array<float, 4> jitter_info; // jitter.x, jitter.y, reset_flag, 0
};
static_assert(sizeof(AlphaMergePushConstants) == 48);

struct SsaaAccumPushConstants {
    u32 width;
    u32 height;
    u32 sample_count;
    u32 pad0;
};
static_assert(sizeof(SsaaAccumPushConstants) == 16);

struct EffectiveAaParams {
    int mode = 0; // 0 = bypass raw, 1 = alpha-FXAA 3.11, 2 = studio HQ 16-step alpha-AA
    float sharpness = 0.0f;
    float subpix = 0.75f;
    float edge_thresh = 0.083f;
    u64 key = 0;
};

s64 CurrentSteadySeconds() noexcept {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

float Halton(u32 index, u32 base) noexcept {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0u) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

std::array<float, 12> IdentityAffine3x4() noexcept {
    return {1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f};
}

std::array<float, 12> MultiplyAffine3x4(const std::array<float, 12>& a,
                                        const std::array<float, 12>& b) noexcept {
    std::array<float, 12> out{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float v = (c == 3) ? a[r * 4 + 3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = v;
        }
    }
    return out;
}

std::array<float, 12> InverseAffine3x4(const std::array<float, 12>& m) noexcept {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9],
                i = m[10];
    const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    if (std::abs(det) < 1e-12f || !std::isfinite(det)) {
        return IdentityAffine3x4();
    }
    const float s = 1.0f / det;
    const std::array<float, 9> r = {(e * i - f * h) * s, (c * h - b * i) * s, (b * f - c * e) * s,
                                    (f * g - d * i) * s, (a * i - c * g) * s, (c * d - a * f) * s,
                                    (d * h - e * g) * s, (b * g - a * h) * s, (a * e - b * d) * s};
    std::array<float, 12> out{};
    for (int row = 0; row < 3; ++row) {
        out[row * 4 + 0] = r[row * 3 + 0];
        out[row * 4 + 1] = r[row * 3 + 1];
        out[row * 4 + 2] = r[row * 3 + 2];
        out[row * 4 + 3] = -(r[row * 3 + 0] * m[3] + r[row * 3 + 1] * m[7] + r[row * 3 + 2] * m[11]);
    }
    return out;
}

bool IsSupportedColorFormat(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
        return true;
    default:
        return false;
    }
}

bool IsSrgbFormat(vk::Format fmt) noexcept {
    return fmt == vk::Format::eR8G8B8A8Srgb || fmt == vk::Format::eB8G8R8A8Srgb;
}

vk::Format ToUnormFormat(vk::Format fmt) noexcept {
    switch (fmt) {
    case vk::Format::eR8G8B8A8Srgb:
        return vk::Format::eR8G8B8A8Unorm;
    case vk::Format::eB8G8R8A8Srgb:
        return vk::Format::eB8G8R8A8Unorm;
    default:
        return fmt;
    }
}

vk::ComponentSwizzle CanonicalSwizzle(vk::ComponentSwizzle sw,
                                      vk::ComponentSwizzle identity_val) noexcept {
    return (sw == vk::ComponentSwizzle::eIdentity) ? identity_val : sw;
}

bool SameMapping(const vk::ComponentMapping& a, const vk::ComponentMapping& b) noexcept {
    return CanonicalSwizzle(a.r, vk::ComponentSwizzle::eR) ==
               CanonicalSwizzle(b.r, vk::ComponentSwizzle::eR) &&
           CanonicalSwizzle(a.g, vk::ComponentSwizzle::eG) ==
               CanonicalSwizzle(b.g, vk::ComponentSwizzle::eG) &&
           CanonicalSwizzle(a.b, vk::ComponentSwizzle::eB) ==
               CanonicalSwizzle(b.b, vk::ComponentSwizzle::eB) &&
           CanonicalSwizzle(a.a, vk::ComponentSwizzle::eA) ==
               CanonicalSwizzle(b.a, vk::ComponentSwizzle::eA);
}

u32 ComputeMipLevels(u32 w, u32 h) noexcept {
    const u32 dim = std::max(w, h);
    if (dim <= 1u) {
        return 1u;
    }
    return static_cast<u32>(std::bit_width(dim));
}

int ResolveDlssPreset() noexcept {
    const auto& s = BbSettings::Get();
    const int p = std::max(0, s.dlss_preset.load(std::memory_order_relaxed));
    if (s.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff) {
        const int aa = s.aa_mode.load(std::memory_order_relaxed);
        if (aa == BbSettings::AaDlaaCnn) {
            return 6;
        }
        if (aa == BbSettings::AaDlaa) {
            return 11;
        }
    }
    return p;
}

EffectiveAaParams ResolveEffectiveParams(BbPortraitRemaster::TargetKind kind, u8 temporal_tag,
                                         int dlss_preset) noexcept {
    EffectiveAaParams p{};
    if (kind == BbPortraitRemaster::TargetKind::Profile) {
        // Load Game studio portraits: always peak studio alpha-AA + subtle crispness.
        p.mode = 2;
        p.sharpness = 0.15f;
        p.subpix = 0.85f;
        p.edge_thresh = 0.045f;
        p.key = (u64(p.mode) << 32) | u64(std::bit_cast<u32>(p.sharpness));
        return p;
    }

    // Character Creation & Status live previews: strictly reflect player's Insert -> Graphics!
    const auto& settings = BbSettings::Get();
    const int upscaler = BbSettings::EffectiveUpscaler();
    const int aa_mode = settings.aa_mode.load(std::memory_order_relaxed);
    const bool game_aa = settings.effects[4].load(std::memory_order_relaxed);
    const float sharp = std::clamp(settings.sharpness.load(std::memory_order_relaxed), 0.0f, 1.0f);

    if (upscaler == BbSettings::UpscalerOff && aa_mode == BbSettings::AaOff && !game_aa) {
        // Anti-aliasing completely Off: bypass studio AA so raw native edges are visible live.
        p.mode = 0;
        p.sharpness = 0.0f;
        p.key = 0ull;
        return p;
    }

    if (upscaler == BbSettings::UpscalerOff &&
        (aa_mode == BbSettings::AaFxaa || aa_mode == BbSettings::AaOff)) {
        p.mode = 1;
        p.sharpness = sharp;
        p.subpix = 0.75f;
        p.edge_thresh = 0.083f;
    } else {
        p.mode = 2;
        p.sharpness = sharp;
        p.subpix = 0.85f;
        p.edge_thresh = 0.045f;
    }
    p.key = (u64(temporal_tag & 0xFu) << 56) | (u64(dlss_preset & 0xFF) << 48) |
            (u64(p.mode) << 32) | u64(std::bit_cast<u32>(p.sharpness));
    return p;
}

void RecordImageBarrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageAspectFlags aspect,
                        vk::ImageLayout old_layout, vk::PipelineStageFlags2 src_stage,
                        vk::AccessFlags2 src_access, vk::ImageLayout new_layout,
                        vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                        u32 base_mip = 0u, u32 mip_count = 1u) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .image = image,
        .subresourceRange = {aspect, base_mip, mip_count, 0u, 1u},
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1u,
        .pImageMemoryBarriers = &barrier,
    });
}

bool CreateHost2D(const Instance& instance, VideoCore::HostImage& out_img,
                  vk::UniqueImageView& out_view, u32 w, u32 h, vk::Format format,
                  vk::ImageUsageFlags usage) {
    const auto device = instance.GetDevice();
    out_view.reset();
    out_img = VideoCore::HostImage{device, instance.GetAllocator()};
    out_img.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {w, h, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    if (!out_img) {
        return false;
    }
    auto [res, view] = device.createImageViewUnique(vk::ImageViewCreateInfo{
        .image = out_img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    });
    if (res != vk::Result::eSuccess) {
        out_img = {};
        return false;
    }
    out_view = std::move(view);
    return true;
}

} // namespace

PortraitStudio::PortraitStudio(const Instance& instance_, Scheduler& scheduler_,
                               VideoCore::TextureCache& texture_cache_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_} {
    const auto device = instance.GetDevice();
    auto build_compute_pipeline = [&](const auto& spv_words, vk::PipelineLayout layout) {
        const auto module = CompileSPV(spv_words, device);
        auto pipe = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = layout,
                }));
        device.destroyShaderModule(module);
        return pipe;
    };

    // 2-binding layout: portrait_studio_aa.comp & portrait_studio_mip.comp
    {
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));

        const vk::PushConstantRange aa_push_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(AaPushConstants),
        };
        aa_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &aa_push_range,
        }));
        aa_pipeline = build_compute_pipeline(PORTRAIT_STUDIO_AA_COMP, *aa_pipeline_layout);

        const vk::PushConstantRange mip_push_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(MipPushConstants),
        };
        mip_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &mip_push_range,
        }));
        mip_pipeline = build_compute_pipeline(PORTRAIT_STUDIO_MIP_COMP, *mip_pipeline_layout);
    }

    // 4-binding layout: camera_motion.comp (depth_tex, motion_img, object_tex, object_tex_u32).
    // Binding 3 (utexture2D object_tex_u32) MUST be declared in the layout even though PortraitStudio
    // dispatches mode=0: AMD LLPC (amdvlk64.dll) crashes on pipeline creation if a SPIR-V binding is
    // absent from VkDescriptorSetLayout (Issue #66).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        motion_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(CameraMotionPush),
        };
        motion_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*motion_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        }));
        motion_pipeline = build_compute_pipeline(CAMERA_MOTION_COMP, *motion_pipeline_layout);

        motion_dummy_u32_image = VideoCore::HostImage(device, instance.GetAllocator());
        motion_dummy_u32_image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR32G32Uint,
            .extent = {1, 1, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        motion_dummy_u32_view = Check(device.createImageViewUnique({
            .image = vk::Image(motion_dummy_u32_image),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32G32Uint,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    }

    // 5-binding layout: portrait_studio_taa.comp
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
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 3,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        taa_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(TaaPushConstants),
        };
        taa_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*taa_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        }));
        taa_pipeline = build_compute_pipeline(PORTRAIT_STUDIO_TAA_COMP, *taa_pipeline_layout);
    }

    // 6-binding layout: portrait_studio_alpha_merge.comp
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
             .descriptorType = vk::DescriptorType::eSampledImage,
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
        }};
        alpha_merge_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(AlphaMergePushConstants),
        };
        alpha_merge_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*alpha_merge_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        }));
        alpha_merge_pipeline =
            build_compute_pipeline(PORTRAIT_STUDIO_ALPHA_MERGE_COMP, *alpha_merge_pipeline_layout);
    }

    // 3-binding layout: portrait_studio_ssaa_accum.comp (raw_src, accum_img, dst_mip0)
    {
        const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        ssaa_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(SsaaAccumPushConstants),
        };
        ssaa_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*ssaa_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_range,
        }));
        ssaa_pipeline =
            build_compute_pipeline(PORTRAIT_STUDIO_SSAA_ACCUM_COMP, *ssaa_pipeline_layout);
    }

    const bool aniso_ok = instance.IsAnisotropicFilteringSupported();
    trilinear_sampler = Check(device.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .mipLodBias = 0.0f,
        .anisotropyEnable = aniso_ok ? VK_TRUE : VK_FALSE,
        .maxAnisotropy = aniso_ok ? std::min(instance.MaxSamplerAnisotropy(), 4.0f) : 1.0f,
        .minLod = 0.0f,
        .maxLod = VK_LOD_CLAMP_NONE,
    }));
}

PortraitStudio::~PortraitStudio() {
    ReleaseChrMakeResources(false);
}

PortraitStudio::TemporalMode PortraitStudio::ResolveChrMakeTemporalMode() const noexcept {
    static const bool env_enabled = [] {
        const char* env = std::getenv("BB_PORTRAIT_TEMPORAL");
        return !(env && env[0] == '0');
    }();
    if (!env_enabled) {
        return TemporalMode::Off;
    }
    if (!BbPortraitRemaster::IsChrMakePreviewActive() &&
        Vulkan::g_last_completed_frame_draws.load(std::memory_order_relaxed) >= 300ull) {
        return TemporalMode::Off;
    }
    const auto& settings = BbSettings::Get();
    const int eff_up = BbSettings::EffectiveUpscaler();
    const int aa_mode = settings.aa_mode.load(std::memory_order_relaxed);

    if (eff_up == BbSettings::UpscalerOff) {
        if (aa_mode == BbSettings::AaSmaaT2x) {
            return TemporalMode::SmaaT2x;
        }
        return TemporalMode::Off;
    }
    if (eff_up == BbSettings::UpscalerDlss) {
        const Dlss* dlss = Dlss::Get();
        if (dlss && dlss->Available() && !dlss_failed.load(std::memory_order_relaxed)) {
            return TemporalMode::Dlaa;
        }
        return TemporalMode::Taa;
    }
    // UpscalerTaa / UpscalerFsr3 / UpscalerFsr4 / UpscalerFsr411 -> Halton-16 studio TAA.
    return TemporalMode::Taa;
}

bool PortraitStudio::IsProfileSsaaActive() const noexcept {
    static const bool env_enabled = [] {
        const char* env = std::getenv("BB_PORTRAIT_SSAA");
        return !(env && env[0] == '0');
    }();
    // Do NOT gate on `g_last_completed_frame_draws < 300`: baking 7+ Load Game portraits in
    // parallel legitimately produces 400+ offscreen draws per frame. `HasActiveProfileBake()` is
    // strictly scoped to TargetKind::Profile InitWait/CloseRender and never fires during gameplay.
    return env_enabled && BbPortraitRemaster::HasActiveProfileBake();
}

bool PortraitStudio::NeedsOffscreenJitter(u32 w, u32 h) const noexcept {
    const bool is_chrmake_dim =
        (w == 1344u && h == 1344u) ||
        (!BbPortraitRemaster::RemasterEnabled() && w == 784u && h == 784u);
    if (is_chrmake_dim) {
        return ResolveChrMakeTemporalMode() != TemporalMode::Off;
    }
    const bool is_profile_dim =
        (w == 512u && h == 512u) ||
        (!BbPortraitRemaster::RemasterEnabled() && w == 128u && h == 128u);
    if (is_profile_dim) {
        return IsProfileSsaaActive();
    }
    return false;
}

void PortraitStudio::OnProfileGBufferDepth(VideoCore::ImageId depth_id, u32 w, u32 h) {
    if (!depth_id || !IsProfileSsaaActive()) {
        return;
    }
    const bool is_profile_dim =
        (w == 512u && h == 512u) ||
        (!BbPortraitRemaster::RemasterEnabled() && w == 128u && h == 128u);
    if (!is_profile_dim) {
        return;
    }
    for (u32 i = 0; i < profile_ssaa.active_depth_count; ++i) {
        if (profile_ssaa.active_depth_ids[i] == depth_id) {
            return;
        }
    }
    if (profile_ssaa.active_depth_count < ProfileSsaaState::kMaxDepthIds) {
        profile_ssaa.active_depth_ids[profile_ssaa.active_depth_count++] = depth_id;
    }
}

void PortraitStudio::NoteProfileColorRender(
    VideoCore::ImageId color_id, const BbPortraitRemaster::RegisteredOffscreenTarget& target) {
    if (!color_id || target.kind != BbPortraitRemaster::TargetKind::Profile ||
        target.slot_index >= ProfileSsaaState::kMaxSlots || !IsProfileSsaaActive()) {
        return;
    }
    const u32 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    auto& cap = profile_ssaa.pending_captures[target.slot_index];
    cap.color_id = color_id;
    cap.color_uid = texture_cache.GetImageUntouched(color_id).image_uid;
    cap.target = target;
    profile_ssaa.slot_render_frame[target.slot_index] = (cur_frame == 0u) ? 1u : cur_frame;
    profile_ssaa.saw_render_this_frame = true;
}

void PortraitStudio::OnChrMakeGBufferDepth(VideoCore::ImageId depth_id, u32 w, u32 h, float x_sign,
                                           float y_sign) {
    if (!depth_id) {
        return;
    }
    const TemporalMode mode = ResolveChrMakeTemporalMode();
    if (mode == TemporalMode::Off) {
        return;
    }
    const u64 uid = texture_cache.GetImageUntouched(depth_id).image_uid;
    if (chr_make.depth_id != depth_id || chr_make.depth_uid != uid || chr_make.depth_w != w ||
        chr_make.depth_h != h) {
        chr_make.depth_id = depth_id;
        chr_make.depth_uid = uid;
        chr_make.depth_w = w;
        chr_make.depth_h = h;
        chr_make.pass_has_camera = false;
        chr_make.force_reset = true;
    }
    chr_make.gbuf_x_sign = x_sign;
    chr_make.gbuf_y_sign = y_sign;

    // Initialize jitter cleanly on first pass or mode transition (phase advances only once per
    // consumed frame in ProcessAndGetView so all opaque + transparent draws share exact jitter).
    if (chr_make.jitter_index == 0u || chr_make.jitter_mode != mode) {
        chr_make.jitter_mode = mode;
        chr_make.jitter_index = 1u;
        if (mode == TemporalMode::SmaaT2x) {
            chr_make.cur_jitter = {-0.25f, -0.25f};
        } else {
            chr_make.cur_jitter = {Halton(1u, 2u) - 0.5f, Halton(1u, 3u) - 0.5f};
        }
        chr_make.prev_jitter = chr_make.cur_jitter;
        chr_make.force_reset = true;
    }
}

void PortraitStudio::OnChrMakeCameraConstants(const float* data) {
    if (!data || chr_make.pass_has_camera || chr_make.depth_w == 0u || chr_make.depth_h == 0u) {
        return;
    }
    // Bloodborne 864-byte scene constants layout:
    //   data[0] = far_plane (>1), data[1] = 1/far_plane, data[4] = width, data[5] = height,
    //   data[8..19] = view (3x4), data[52,57,62,63] = proj, data[180..191] = inv_view (3x4).
    const float far_plane = data[0];
    if (!std::isfinite(far_plane) || far_plane <= 1.0f || far_plane > 1e6f) {
        return;
    }
    if (!std::isfinite(data[1]) || std::abs(far_plane * data[1] - 1.0f) > 1e-3f) {
        return;
    }
    if (!std::isfinite(data[4]) || !std::isfinite(data[5]) || data[4] < 64.0f || data[5] < 64.0f) {
        return;
    }
    if (!std::isfinite(data[52]) || !std::isfinite(data[57]) || !std::isfinite(data[62]) ||
        !std::isfinite(data[63]) || std::abs(data[52]) < 1e-3f || std::abs(data[57]) < 1e-3f) {
        return;
    }

    CameraState cam{};
    std::memcpy(cam.view.data(), data + 8, 12 * sizeof(float));
    std::memcpy(cam.inv_view.data(), data + 180, 12 * sizeof(float));
    for (float v : cam.view) {
        if (!std::isfinite(v)) {
            return;
        }
    }
    const auto computed_inv = InverseAffine3x4(cam.view);
    float inv_gap = 0.0f;
    for (int i = 0; i < 12; ++i) {
        if (!std::isfinite(cam.inv_view[i])) {
            inv_gap = 999.0f;
            break;
        }
        inv_gap = std::max(inv_gap, std::abs(computed_inv[i] - cam.inv_view[i]));
    }
    if (inv_gap > 1e-2f) {
        cam.inv_view = computed_inv;
    }

    const float y_sign =
        chr_make.gbuf_y_sign * (BbToggle::Disabled(BbToggle::CameraYFlip) ? -1.0f : 1.0f);
    cam.proj = {data[52] * chr_make.gbuf_x_sign, data[57] * y_sign, data[62], data[63]};
    cam.valid = true;

    chr_make.pass_camera = cam;
    chr_make.pass_has_camera = true;

    if (!chr_make.logged_camera) {
        chr_make.logged_camera = true;
        std::printf("PortraitStudio: captured ChrMake camera (depth=%ux%u, cb=%.0fx%.0f, far=%.1f, "
                    "proj=(%.3f, %.3f, %.5f, %.5f), inv_gap=%.4f)\n",
                    chr_make.depth_w, chr_make.depth_h, data[4], data[5], far_plane, cam.proj[0],
                    cam.proj[1], cam.proj[2], cam.proj[3], inv_gap);
    }
}

std::array<float, 2> PortraitStudio::JitterForDepth(VideoCore::ImageId depth_id) const noexcept {
    if (!depth_id) {
        return {};
    }
    if (depth_id == chr_make.depth_id && ResolveChrMakeTemporalMode() != TemporalMode::Off) {
        return chr_make.cur_jitter;
    }
    if (profile_ssaa.active_depth_count > 0u && IsProfileSsaaActive()) {
        for (u32 i = 0; i < profile_ssaa.active_depth_count; ++i) {
            if (profile_ssaa.active_depth_ids[i] == depth_id) {
                return profile_ssaa.cur_jitter;
            }
        }
    }
    return {};
}

bool PortraitStudio::EnsureSlotOutputImageLocked(Slot& slot, u32 w, u32 h,
                                                 std::vector<Slot>& destroy_now) {
    const auto device = instance.GetDevice();
    if (w < 64u || h < 64u || w > 2048u || h > 2048u) {
        return false;
    }
    const u32 levels = ComputeMipLevels(w, h);
    if (!slot.image || slot.width != w || slot.height != h || slot.mip_levels != levels) {
        if (slot.image) {
            Slot old_out{};
            old_out.image = std::move(slot.image);
            old_out.mip_storage_views = std::move(slot.mip_storage_views);
            old_out.mip_sampled_views = std::move(slot.mip_sampled_views);
            old_out.out_view_unorm = std::move(slot.out_view_unorm);
            old_out.out_view_srgb = std::move(slot.out_view_srgb);
            old_out.last_used_tick = slot.last_used_tick;
            RetireOrDestroyLocked(std::move(old_out), destroy_now);
        }
        slot.mip_storage_views.clear();
        slot.mip_sampled_views.clear();
        slot.out_view_unorm.reset();
        slot.out_view_srgb.reset();
        slot.image = VideoCore::HostImage{device, instance.GetAllocator()};
        slot.image.Create(vk::ImageCreateInfo{
            .flags = vk::ImageCreateFlagBits::eMutableFormat,
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .extent = {w, h, 1},
            .mipLevels = levels,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        if (!slot.image) {
            slot.width = 0;
            slot.height = 0;
            slot.mip_levels = 1;
            return false;
        }
        slot.width = w;
        slot.height = h;
        slot.mip_levels = levels;
        slot.processed_write_tick = ~0ull;
        slot.processed_settings_key = ~0ull;
        slot.ssaa_locked = false;
        slot.ssaa_sample_count = 0u;
        slot.ssaa_phase_mask = 0u;
        slot.cached_upload_gen = ~0u;
        slot.cached_hash_hi = 0ull;
        slot.cached_hash_lo = 0ull;
        slot.disk_save_queued = false;

        slot.mip_storage_views.reserve(levels);
        slot.mip_sampled_views.reserve(levels);
        for (u32 m = 0; m < levels; ++m) {
            auto [res_st, view_st] = device.createImageViewUnique(vk::ImageViewCreateInfo{
                .image = slot.image.image,
                .viewType = vk::ImageViewType::e2D,
                .format = vk::Format::eR8G8B8A8Unorm,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, m, 1, 0, 1},
            });
            if (res_st != vk::Result::eSuccess) {
                return false;
            }
            slot.mip_storage_views.push_back(std::move(view_st));

            const vk::ImageViewUsageCreateInfo sampled_usage{
                .usage = vk::ImageUsageFlagBits::eSampled,
            };
            auto [res_sp, view_sp] = device.createImageViewUnique(vk::ImageViewCreateInfo{
                .pNext = &sampled_usage,
                .image = slot.image.image,
                .viewType = vk::ImageViewType::e2D,
                .format = vk::Format::eR8G8B8A8Unorm,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, m, 1, 0, 1},
            });
            if (res_sp != vk::Result::eSuccess) {
                return false;
            }
            slot.mip_sampled_views.push_back(std::move(view_sp));
        }

        const vk::ImageViewUsageCreateInfo sampled_usage{
            .usage = vk::ImageUsageFlagBits::eSampled,
        };
        auto [res_unorm, v_unorm] = device.createImageViewUnique(vk::ImageViewCreateInfo{
            .pNext = &sampled_usage,
            .image = slot.image.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, levels, 0, 1},
        });
        if (res_unorm != vk::Result::eSuccess) {
            return false;
        }
        slot.out_view_unorm = std::move(v_unorm);

        auto [res_srgb, v_srgb] = device.createImageViewUnique(vk::ImageViewCreateInfo{
            .pNext = &sampled_usage,
            .image = slot.image.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Srgb,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, levels, 0, 1},
        });
        if (res_srgb != vk::Result::eSuccess) {
            return false;
        }
        slot.out_view_srgb = std::move(v_srgb);
    }
    return true;
}

bool PortraitStudio::EnsureSlotViews(Slot& slot, VideoCore::Image& src_image,
                                     const VideoCore::ImageViewInfo& info,
                                     std::vector<Slot>& destroy_now) {
    const auto device = instance.GetDevice();
    if (!EnsureSlotOutputImageLocked(slot, src_image.info.size.width, src_image.info.size.height,
                                     destroy_now)) {
        return false;
    }

    const vk::Format raw_fmt = ToUnormFormat(info.format);
    if (slot.src_image != src_image.GetImage() || slot.src_format != raw_fmt ||
        !SameMapping(slot.src_mapping, info.mapping) || !slot.src_view) {
        slot.src_image = src_image.GetImage();
        slot.src_format = raw_fmt;
        slot.src_mapping = info.mapping;
        const vk::ImageViewUsageCreateInfo sampled_usage{
            .usage = vk::ImageUsageFlagBits::eSampled,
        };
        auto [res, created] = device.createImageViewUnique(vk::ImageViewCreateInfo{
            .pNext = &sampled_usage,
            .image = slot.src_image,
            .viewType = vk::ImageViewType::e2D,
            .format = raw_fmt,
            .components = info.mapping,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        });
        if (res != vk::Result::eSuccess) {
            slot.src_view.reset();
            return false;
        }
        slot.src_view = std::move(created);
        slot.processed_write_tick = ~0ull;
        slot.ssaa_locked = false;
        slot.ssaa_sample_count = 0u;
        slot.ssaa_phase_mask = 0u;
        slot.cached_upload_gen = ~0u;
        slot.disk_save_queued = false;
    }
    return true;
}

bool PortraitStudio::EnsureSlotSsaaAccum(Slot& slot) {
    if (slot.ssaa_accum && slot.ssaa_accum_view) {
        return true;
    }
    return CreateHost2D(instance, slot.ssaa_accum, slot.ssaa_accum_view, slot.width, slot.height,
                        vk::Format::eR16G16B16A16Sfloat,
                        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled);
}

bool PortraitStudio::AccumulateProfileSample(
    Runtime& runtime, VideoCore::Image& image, const VideoCore::ImageViewInfo& info,
    const BbPortraitRemaster::RegisteredOffscreenTarget& target, vk::ImageView& out_view_result) {
    if (target.kind != BbPortraitRemaster::TargetKind::Profile || !IsProfileSsaaActive()) {
        return false;
    }
    const u64 uid = image.image_uid;
    const u64 cur_write_tick = image.gpu_write_tick;
    const u32 cur_render_frame = (target.slot_index < ProfileSsaaState::kMaxSlots)
                                     ? profile_ssaa.slot_render_frame[target.slot_index]
                                     : 0u;
    const bool srgb = IsSrgbFormat(info.format);
    const u32 phase = profile_ssaa.global_phase & 15u;

    bool need_accum = false;
    u32 sample_count = 0;
    bool just_locked = false;
    vk::ImageView src_view_h{};
    vk::Image accum_img_h{};
    vk::ImageView accum_view_h{};
    vk::Image target_h{};
    u32 w = 0, h = 0, levels = 1;
    std::vector<vk::ImageView> storage_views;
    std::vector<vk::ImageView> sampled_views;

    std::vector<Slot> destroy_now;
    {
        std::scoped_lock lk{cache_mutex};
        auto& slot = slots[uid];
        if (!EnsureSlotViews(slot, image, info, destroy_now)) {
            slots.erase(uid);
            return false;
        }
        has_live_slots.store(true, std::memory_order_release);
        slot.last_used_tick = scheduler.CurrentTick();
        slot.last_used_second = CurrentSteadySeconds();
        out_view_result = srgb ? *slot.out_view_srgb : *slot.out_view_unorm;

        if (slot.ssaa_bake_gen != target.bake_generation) {
            slot.ssaa_bake_gen = target.bake_generation;
            slot.ssaa_sample_count = 0u;
            slot.ssaa_phase_mask = 0u;
            slot.ssaa_last_write_tick = ~0ull;
            slot.ssaa_last_render_frame = ~0u;
            slot.ssaa_warmup_seen = 0u;
            slot.ssaa_locked = false;
            slot.disk_save_queued = false;
        }
        if (slot.ssaa_locked) {
            return true;
        }
        const bool new_render =
            (cur_render_frame != 0u && cur_render_frame != slot.ssaa_last_render_frame) ||
            (cur_write_tick != 0ull && cur_write_tick != slot.ssaa_last_write_tick);
        if (!new_render) {
            return slot.ssaa_sample_count > 0u;
        }
        // Skip the very first frame immediately after Enable() so all 16 SSAA samples have settled
        // lighting/SSAO (Step 2 AA displays Frame 0 cleanly in the meantime).
        if (slot.ssaa_warmup_seen < 1u) {
            slot.ssaa_warmup_seen = 1u;
            slot.ssaa_last_write_tick = cur_write_tick;
            slot.ssaa_last_render_frame = cur_render_frame;
            return false;
        }
        if ((slot.ssaa_phase_mask & (1u << phase)) != 0u) {
            return slot.ssaa_sample_count > 0u;
        }
        if (!EnsureSlotSsaaAccum(slot)) {
            return false;
        }

        slot.ssaa_phase_mask |= (1u << phase);
        slot.ssaa_sample_count += 1u;
        slot.ssaa_last_write_tick = cur_write_tick;
        slot.ssaa_last_render_frame = cur_render_frame;
        slot.processed_write_tick = cur_write_tick;
        if (slot.ssaa_sample_count >= ProfileSsaaState::kNumSamples) {
            slot.ssaa_locked = true;
            just_locked = true;
        }
        sample_count = slot.ssaa_sample_count;
        need_accum = true;
        src_view_h = *slot.src_view;
        accum_img_h = vk::Image{slot.ssaa_accum.image};
        accum_view_h = *slot.ssaa_accum_view;
        target_h = vk::Image{slot.image.image};
        w = slot.width;
        h = slot.height;
        levels = slot.mip_levels;
        storage_views.reserve(levels);
        sampled_views.reserve(levels);
        for (u32 m = 0; m < levels; ++m) {
            storage_views.push_back(*slot.mip_storage_views[m]);
            sampled_views.push_back(*slot.mip_sampled_views[m]);
        }
    }

    if (need_accum) {
        scheduler.EndRendering();
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
        scheduler.BumpPushConstantsEpoch();

        const SsaaAccumPushConstants ssaa_push{
            .width = w,
            .height = h,
            .sample_count = sample_count,
            .pad0 = 0u,
        };

        // Step 5: On final 16/16 sample completion, allocate a zero-stall async readback buffer
        // to persist the 512x512 studio portrait to `user/cache/<serial>/portraits/<hash>.bbp`.
        VkBuffer rb_buf{};
        VmaAllocation rb_alloc{};
        VmaAllocationInfo rb_info{};
        BbPortraitRemaster::CachedPortraitPayload cache_meta{};
        const VkDeviceSize rb_bytes = VkDeviceSize(w) * h * 4u;
        bool do_disk_save = false;
        if (just_locked && BbPortraitRemaster::GetProfileCacheState(target.slot_index, cache_meta) &&
            cache_meta.want_save && (cache_meta.hash_hi != 0ull || cache_meta.hash_lo != 0ull)) {
            bool already_queued = false;
            {
                std::scoped_lock lk{cache_mutex};
                if (auto it = slots.find(uid); it != slots.end()) {
                    already_queued = it->second.disk_save_queued;
                    if (!already_queued) {
                        it->second.disk_save_queued = true;
                    }
                }
            }
            if (!already_queued) {
                const VkBufferCreateInfo bci{
                    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                    .size = rb_bytes,
                    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                };
                const VmaAllocationCreateInfo aci{
                    .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                             VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
                    .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                };
                if (vmaCreateBuffer(instance.GetAllocator(), &bci, &aci, &rb_buf, &rb_alloc,
                                    &rb_info) == VK_SUCCESS) {
                    do_disk_save = true;
                }
            }
        }

        scheduler.Record([this, ssaa_pipe = *ssaa_pipeline, ssaa_layout = *ssaa_pipeline_layout,
                          src_view = src_view_h, accum_img = accum_img_h, accum_view = accum_view_h,
                          target_img = target_h, st_views = std::move(storage_views),
                          sp_views = std::move(sampled_views), w, h, levels, sample_count,
                          ssaa_push, do_disk_save, rb_buf](vk::CommandBuffer cmdbuf) {
            const auto all = vk::PipelineStageFlagBits2::eAllCommands;
            const auto rw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
            RecordImageBarrier(
                cmdbuf, accum_img, vk::ImageAspectFlagBits::eColor,
                sample_count <= 1u ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral,
                sample_count <= 1u ? all : vk::PipelineStageFlagBits2::eComputeShader,
                sample_count <= 1u ? vk::AccessFlagBits2::eNone : vk::AccessFlagBits2::eShaderWrite,
                vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader, rw);
            RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                               vk::ImageLayout::eUndefined, all, rw, vk::ImageLayout::eGeneral,
                               vk::PipelineStageFlagBits2::eComputeShader,
                               vk::AccessFlagBits2::eShaderWrite, 0u, levels);

            const vk::DescriptorImageInfo src_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = src_view,
                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            };
            const vk::DescriptorImageInfo acc_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = accum_view,
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const vk::DescriptorImageInfo dst_info{
                .sampler = VK_NULL_HANDLE,
                .imageView = st_views[0],
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            const std::array<vk::WriteDescriptorSet, 3> writes{{
                {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &src_info},
                {.dstBinding = 1,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &acc_info},
                {.dstBinding = 2,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &dst_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ssaa_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, ssaa_layout, 0, writes);
            cmdbuf.pushConstants(ssaa_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 sizeof(ssaa_push), &ssaa_push);
            cmdbuf.dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

            RecordMipPyramid(cmdbuf, target_img, st_views, sp_views, w, h, levels);

            if (do_disk_save) {
                RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                                   vk::ImageLayout::eShaderReadOnlyOptimal,
                                   vk::PipelineStageFlagBits2::eComputeShader,
                                   vk::AccessFlagBits2::eShaderRead,
                                   vk::ImageLayout::eTransferSrcOptimal,
                                   vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferRead, 0u, 1u);
                const vk::BufferImageCopy region{
                    .bufferOffset = 0u,
                    .bufferRowLength = 0u,
                    .bufferImageHeight = 0u,
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                    .imageOffset = {0, 0, 0},
                    .imageExtent = {w, h, 1u},
                };
                cmdbuf.copyImageToBuffer(target_img, vk::ImageLayout::eTransferSrcOptimal, rb_buf,
                                         region);
                RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                                   vk::ImageLayout::eTransferSrcOptimal,
                                   vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferRead,
                                   vk::ImageLayout::eShaderReadOnlyOptimal, all,
                                   vk::AccessFlagBits2::eShaderRead, 0u, 1u);
            }
        });

        if (do_disk_save) {
            scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), rb_buf, rb_alloc,
                                              rb_info, slot_idx = target.slot_index,
                                              hash_hi = cache_meta.hash_hi,
                                              hash_lo = cache_meta.hash_lo, w, h, rb_bytes]() {
                vmaInvalidateAllocation(allocator, rb_alloc, 0, VK_WHOLE_SIZE);
                BbPortraitRemaster::SaveProfilePortraitToDisk(
                    slot_idx, hash_hi, hash_lo, w, h, rb_info.pMappedData,
                    static_cast<std::size_t>(rb_bytes));
                vmaDestroyBuffer(allocator, rb_buf, rb_alloc);
            });
        }

        {
            std::scoped_lock lk{cache_mutex};
            if (auto it = slots.find(uid); it != slots.end()) {
                it->second.last_used_tick = scheduler.CurrentTick();
            }
        }

        if (just_locked) {
            BbPortraitRemaster::NotifyProfileSsaaComplete(target.slot_index);
            std::printf("PortraitStudio: SYSTEX_Menu_Profile%02u 16x Halton SSAA studio bake "
                        "complete (%ux%u, %u mips)\n",
                        target.slot_index, w, h, levels);
        }
    }
    return true;
}

void PortraitStudio::OnFrameEnd(Runtime& runtime) {
    if (!IsProfileSsaaActive()) {
        if (profile_ssaa.active_depth_count != 0u || profile_ssaa.saw_render_this_frame) {
            profile_ssaa.active_depth_count = 0u;
            profile_ssaa.saw_render_this_frame = false;
            for (auto& cap : profile_ssaa.pending_captures) {
                cap = {};
            }
        }
        return;
    }

    // Only flush and advance the 16-phase Halton(2, 3) sequence when at least one Profile target
    // actually rendered during this frame (prevents premature phase advance when Maintenance()
    // runs at the start of a frame before offscreen draws execute).
    if (!profile_ssaa.saw_render_this_frame) {
        return;
    }

    // Accumulate any Load Game portrait targets rendered this frame that Scaleform did not sample
    // directly (for example scrolled-off slots Profile05..09).
    for (auto& cap : profile_ssaa.pending_captures) {
        if (!cap.color_id) {
            continue;
        }
        auto& img = texture_cache.GetImage(cap.color_id);
        if (img.image_uid != cap.color_uid || !IsSupportedColorFormat(img.info.pixel_format)) {
            cap = {};
            continue;
        }
        VideoCore::ImageViewInfo vi{};
        vi.type = Gcn::ImageType::Color2D;
        vi.format = ToUnormFormat(img.info.pixel_format);
        // Preserve any already-established Scaleform swizzle mapping so OnFrameEnd never
        // triggers a spurious EnsureSlotViews reset on visible Profile00..04 slots.
        {
            std::scoped_lock lk{cache_mutex};
            if (auto it = slots.find(img.image_uid); it != slots.end() && it->second.src_view) {
                vi.mapping = it->second.src_mapping;
            }
        }
        vk::ImageView ignored{};
        AccumulateProfileSample(runtime, img, vi, cap.target, ignored);
        cap = {};
    }

    // Advance the shared 16-phase Halton(2, 3) sub-pixel offset once per rendered Profile frame.
    profile_ssaa.global_phase = (profile_ssaa.global_phase + 1u) % ProfileSsaaState::kNumSamples;
    const u32 h_idx = profile_ssaa.global_phase + 1u;
    profile_ssaa.cur_jitter = {Halton(h_idx, 2u) - 0.5f, Halton(h_idx, 3u) - 0.5f};
    profile_ssaa.saw_render_this_frame = false;
}

bool PortraitStudio::EnsureChrMakeResources(u32 w, u32 h, bool need_dlss, bool need_taa) {
    const auto usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage;
    if (chr_make.res_w != w || chr_make.res_h != h) {
        if (chr_make.HasGpuResources() && chr_make.last_used_tick != 0 &&
            !scheduler.IsFree(chr_make.last_used_tick)) {
            scheduler.Wait(chr_make.last_used_tick);
        }
        chr_make.motion_view.reset();
        chr_make.motion_image = {};
        chr_make.dlss_out_view.reset();
        chr_make.dlss_out_image = {};
        for (int i = 0; i < 2; ++i) {
            chr_make.taa_views[i].reset();
            chr_make.taa_history[i] = {};
            chr_make.alpha_views[i].reset();
            chr_make.alpha_history[i] = {};
        }
        chr_make.res_w = w;
        chr_make.res_h = h;
        chr_make.force_reset = true;
    }

    if (!chr_make.motion_image &&
        !CreateHost2D(instance, chr_make.motion_image, chr_make.motion_view, w, h,
                      vk::Format::eR16G16Sfloat, usage)) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        if (!chr_make.alpha_history[i] &&
            !CreateHost2D(instance, chr_make.alpha_history[i], chr_make.alpha_views[i], w, h,
                          vk::Format::eR8Unorm, usage)) {
            return false;
        }
    }
    if (need_dlss && !chr_make.dlss_out_image &&
        !CreateHost2D(instance, chr_make.dlss_out_image, chr_make.dlss_out_view, w, h,
                      vk::Format::eR16G16B16A16Sfloat, usage)) {
        return false;
    }
    if (need_taa) {
        for (int i = 0; i < 2; ++i) {
            if (!chr_make.taa_history[i] &&
                !CreateHost2D(instance, chr_make.taa_history[i], chr_make.taa_views[i], w, h,
                              vk::Format::eR16G16B16A16Sfloat, usage)) {
                return false;
            }
        }
    }
    return true;
}

vk::ImageView PortraitStudio::EnsureChrMakeDepthView(const VideoCore::Image& depth_img) {
    const vk::Image img = depth_img.GetImage();
    const vk::Format fmt = depth_img.info.pixel_format;
    if (chr_make.cached_depth_img == img && chr_make.cached_depth_fmt == fmt &&
        chr_make.cached_depth_view) {
        return *chr_make.cached_depth_view;
    }
    if (chr_make.cached_depth_view && chr_make.last_used_tick != 0 &&
        !scheduler.IsFree(chr_make.last_used_tick)) {
        scheduler.Wait(chr_make.last_used_tick);
    }
    auto [res, view] = instance.GetDevice().createImageViewUnique(vk::ImageViewCreateInfo{
        .image = img,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0u, 1u, 0u, 1u},
    });
    if (res != vk::Result::eSuccess) {
        chr_make.cached_depth_view.reset();
        chr_make.cached_depth_img = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    chr_make.cached_depth_img = img;
    chr_make.cached_depth_fmt = fmt;
    chr_make.cached_depth_view = std::move(view);
    return *chr_make.cached_depth_view;
}

void PortraitStudio::ReleaseChrMakeResources(bool wait_idle) {
    if (chr_make.owns_dlss_feature) {
        if (Dlss* dlss = Dlss::Get(); dlss && dlss->HasFeature(chr_make.owned_dlss_desc)) {
            if (wait_idle) {
                scheduler.WaitSubmittedWork();
            }
            dlss->ReleaseFeature();
            std::printf("PortraitStudio: released lazy ChrMakePreview DLAA feature (0 MiB "
                        "retained in gameplay)\n");
        }
        chr_make.owns_dlss_feature = false;
        chr_make.owned_dlss_desc = {};
    }
    if (!chr_make.HasGpuResources()) {
        return;
    }
    if (wait_idle && chr_make.last_used_tick != 0 && !scheduler.IsFree(chr_make.last_used_tick)) {
        return; // Wait until next Maintenance() tick once GPU finishes reading it.
    }
    chr_make.motion_view.reset();
    chr_make.motion_image = {};
    chr_make.dlss_out_view.reset();
    chr_make.dlss_out_image = {};
    for (int i = 0; i < 2; ++i) {
        chr_make.taa_views[i].reset();
        chr_make.taa_history[i] = {};
        chr_make.alpha_views[i].reset();
        chr_make.alpha_history[i] = {};
    }
    chr_make.cached_depth_view.reset();
    chr_make.cached_depth_img = VK_NULL_HANDLE;
    chr_make.cached_depth_fmt = vk::Format::eUndefined;
    chr_make.res_w = 0;
    chr_make.res_h = 0;
    chr_make.has_prev_frame = false;
    chr_make.force_reset = true;
    chr_make.cur_camera = {};
    chr_make.prev_camera = {};
    chr_make.pass_has_camera = false;
    chr_make.active_target_uid = 0;
    chr_make.active_mode = TemporalMode::Off;
    chr_make.active_dlss_preset = -1;
}

void PortraitStudio::RecordMipPyramid(vk::CommandBuffer cmdbuf, vk::Image target_img,
                                      const std::vector<vk::ImageView>& storage_views,
                                      const std::vector<vk::ImageView>& sampled_views, u32 w, u32 h,
                                      u32 levels, bool mip0_already_read_only) const {
    if (levels <= 1u) {
        if (!mip0_already_read_only) {
            RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                               vk::ImageLayout::eGeneral,
                               vk::PipelineStageFlagBits2::eComputeShader,
                               vk::AccessFlagBits2::eShaderWrite,
                               vk::ImageLayout::eShaderReadOnlyOptimal,
                               vk::PipelineStageFlagBits2::eAllCommands,
                               vk::AccessFlagBits2::eShaderRead, 0u, 1u);
        }
        return;
    }
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *mip_pipeline);
    u32 prev_w = w;
    u32 prev_h = h;
    for (u32 m = 1u; m < levels; ++m) {
        if (!(m == 1u && mip0_already_read_only)) {
            RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                               vk::ImageLayout::eGeneral,
                               vk::PipelineStageFlagBits2::eComputeShader,
                               vk::AccessFlagBits2::eShaderWrite,
                               vk::ImageLayout::eShaderReadOnlyOptimal,
                               vk::PipelineStageFlagBits2::eComputeShader |
                                   vk::PipelineStageFlagBits2::eFragmentShader,
                               vk::AccessFlagBits2::eShaderRead, m - 1u, 1u);
        }

        const u32 cur_w = std::max(1u, prev_w >> 1u);
        const u32 cur_h = std::max(1u, prev_h >> 1u);
        const MipPushConstants mip_push{
            .src_w = static_cast<s32>(prev_w),
            .src_h = static_cast<s32>(prev_h),
            .dst_w = static_cast<s32>(cur_w),
            .dst_h = static_cast<s32>(cur_h),
        };
        const vk::DescriptorImageInfo mip_src{
            .sampler = VK_NULL_HANDLE,
            .imageView = sampled_views[m - 1u],
            .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        };
        const vk::DescriptorImageInfo mip_dst{
            .sampler = VK_NULL_HANDLE,
            .imageView = storage_views[m],
            .imageLayout = vk::ImageLayout::eGeneral,
        };
        const std::array<vk::WriteDescriptorSet, 2> writes{{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &mip_src},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &mip_dst},
        }};
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *mip_pipeline_layout, 0,
                                    writes);
        cmdbuf.pushConstants(*mip_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(mip_push), &mip_push);
        cmdbuf.dispatch((cur_w + 7u) / 8u, (cur_h + 7u) / 8u, 1u);

        prev_w = cur_w;
        prev_h = cur_h;
    }

    // Transition final mip level from GENERAL -> SHADER_READ_ONLY_OPTIMAL.
    RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                       vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                       vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eShaderReadOnlyOptimal,
                       vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eShaderRead,
                       levels - 1u, 1u);
}

void PortraitStudio::RetireOrDestroyLocked(Slot&& slot, std::vector<Slot>& destroy_now) {
    if (slot.last_used_tick != 0 && !scheduler.IsFree(slot.last_used_tick)) {
        retired.push_back(std::move(slot));
    } else {
        destroy_now.push_back(std::move(slot));
    }
}

void PortraitStudio::OnImageDeleted(u64 image_uid) {
    if (image_uid == chr_make.depth_uid) {
        chr_make.depth_id = {};
        chr_make.depth_uid = 0;
        chr_make.cached_depth_img = VK_NULL_HANDLE;
        chr_make.cached_depth_view.reset();
        chr_make.force_reset = true;
    }
    if (image_uid == chr_make.active_target_uid) {
        chr_make.active_target_uid = 0;
        chr_make.force_reset = true;
    }
    for (auto& cap : profile_ssaa.pending_captures) {
        if (cap.color_uid == image_uid) {
            cap = {};
        }
    }

    std::vector<Slot> destroy_now;
    {
        std::scoped_lock lk{cache_mutex};
        if (auto it = slots.find(image_uid); it != slots.end()) {
            RetireOrDestroyLocked(std::move(it->second), destroy_now);
            slots.erase(it);
        }
    }
}

void PortraitStudio::Maintenance(Runtime& runtime) {
    // Ensure Profile SSAA phase advances on every frame boundary even if the display pass was
    // handled by NativeStream/PassFusion without entering DrawRecord's IsDisplayBuffer branch.
    OnFrameEnd(runtime);

    // Zero-cost steady-gameplay fast path: skip clock + mutex when no portraits or ChrMake
    // temporal targets exist.
    if (!has_live_slots.load(std::memory_order_acquire) && !chr_make.HasGpuResources() &&
        chr_make.last_used_second == 0) [[likely]] {
        return;
    }

    const s64 now_s = CurrentSteadySeconds();
    const bool gameplay_active =
        !BbPortraitRemaster::IsChrMakePreviewActive() &&
        Vulkan::g_last_completed_frame_draws.load(std::memory_order_relaxed) >= 300ull;

    if (gameplay_active || (chr_make.last_used_second > 0 && now_s - chr_make.last_used_second > 3)) {
        ReleaseChrMakeResources(true);
    }

    std::vector<Slot> destroy_now;
    {
        std::scoped_lock lk{cache_mutex};
        for (auto it = retired.begin(); it != retired.end();) {
            if (it->last_used_tick == 0 || scheduler.IsFree(it->last_used_tick)) {
                destroy_now.push_back(std::move(*it));
                it = retired.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = slots.begin(); it != slots.end();) {
            if (it->second.ssaa_locked && it->second.ssaa_accum &&
                (it->second.last_used_tick == 0 || scheduler.IsFree(it->second.last_used_tick))) {
                // Free the temporary 2 MiB RGBA16F SSAA accumulation buffer as soon as the 16x
                // portrait is locked and GPU work is done (keep mipmapped slot.image for UI!).
                it->second.ssaa_accum_view.reset();
                it->second.ssaa_accum = {};
            }
            if (now_s - it->second.last_used_second > 10 &&
                (it->second.last_used_tick == 0 || scheduler.IsFree(it->second.last_used_tick))) {
                destroy_now.push_back(std::move(it->second));
                it = slots.erase(it);
            } else {
                ++it;
            }
        }
        bool any_cached = false;
        for (auto& cslot : cached_profile_slots) {
            if (cslot.image && now_s - cslot.last_used_second > 10 &&
                (cslot.last_used_tick == 0 || scheduler.IsFree(cslot.last_used_tick))) {
                destroy_now.push_back(std::move(cslot));
                cslot = Slot{};
            } else if (cslot.image) {
                any_cached = true;
            }
        }
        if (slots.empty() && retired.empty() && !any_cached) {
            has_live_slots.store(false, std::memory_order_release);
        }
    }
}

PortraitStudioBinding PortraitStudio::TryGetCachedProfileView(
    const BbPortraitRemaster::RegisteredOffscreenTarget& target, vk::Format view_format, u32 desc_w,
    u32 desc_h) {
    if (target.kind != BbPortraitRemaster::TargetKind::Profile ||
        target.slot_index >= cached_profile_slots.size() || !IsSupportedColorFormat(view_format)) {
        return {};
    }
    BbPortraitRemaster::CachedPortraitPayload cached{};
    if (!BbPortraitRemaster::GetProfileCacheState(target.slot_index, cached) ||
        !cached.rgba_pixels || cached.width != desc_w || cached.height != desc_h ||
        cached.rgba_pixels->size() != std::size_t(cached.width) * cached.height * 4u) {
        return {};
    }

    const u32 slot_idx = target.slot_index;
    const bool srgb = IsSrgbFormat(view_format);
    bool need_upload = false;
    vk::Image target_h{};
    u32 w = 0, h = 0, levels = 1;
    std::vector<vk::ImageView> storage_views;
    std::vector<vk::ImageView> sampled_views;
    vk::ImageView out_view{};
    std::vector<Slot> destroy_now;

    {
        std::scoped_lock lk{cache_mutex};
        auto& slot = cached_profile_slots[slot_idx];
        const bool payload_changed =
            !slot.image || slot.width != cached.width || slot.height != cached.height ||
            !slot.ssaa_locked || slot.cached_upload_gen != cached.cache_gen ||
            slot.cached_hash_hi != cached.hash_hi || slot.cached_hash_lo != cached.hash_lo;
        // If replacing an in-flight cached portrait (e.g. after save deletion/reordering), retire
        // the old HostImage so we never overwrite a VkImage that is still being sampled on GPU.
        if (payload_changed && slot.image && slot.last_used_tick != 0 &&
            !scheduler.IsFree(slot.last_used_tick)) {
            RetireOrDestroyLocked(std::move(slot), destroy_now);
            slot = Slot{};
        }
        if (EnsureSlotOutputImageLocked(slot, cached.width, cached.height, destroy_now)) {
            has_live_slots.store(true, std::memory_order_release);
            out_view = srgb ? *slot.out_view_srgb : *slot.out_view_unorm;
            if (!slot.ssaa_locked || slot.cached_upload_gen != cached.cache_gen ||
                slot.cached_hash_hi != cached.hash_hi || slot.cached_hash_lo != cached.hash_lo) {
                slot.ssaa_locked = true;
                slot.ssaa_bake_gen = target.bake_generation;
                slot.cached_upload_gen = cached.cache_gen;
                slot.cached_hash_hi = cached.hash_hi;
                slot.cached_hash_lo = cached.hash_lo;
                need_upload = true;
                target_h = vk::Image{slot.image.image};
                w = slot.width;
                h = slot.height;
                levels = slot.mip_levels;
                storage_views.reserve(levels);
                sampled_views.reserve(levels);
                for (u32 m = 0; m < levels; ++m) {
                    storage_views.push_back(*slot.mip_storage_views[m]);
                    sampled_views.push_back(*slot.mip_sampled_views[m]);
                }
            }
            slot.last_used_tick = scheduler.CurrentTick();
            slot.last_used_second = CurrentSteadySeconds();
        }
    }

    if (out_view && need_upload) {
        const VkDeviceSize byte_size = cached.rgba_pixels->size();
        const VkBufferCreateInfo bci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = byte_size,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        };
        const VmaAllocationCreateInfo aci{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        };
        VkBuffer stg_buf{};
        VmaAllocation stg_alloc{};
        VmaAllocationInfo stg_info{};
        if (vmaCreateBuffer(instance.GetAllocator(), &bci, &aci, &stg_buf, &stg_alloc,
                            &stg_info) == VK_SUCCESS) {
            std::memcpy(stg_info.pMappedData, cached.rgba_pixels->data(), byte_size);
            vmaFlushAllocation(instance.GetAllocator(), stg_alloc, 0, VK_WHOLE_SIZE);
            scheduler.EndRendering();
            scheduler.BumpPushConstantsEpoch();
            scheduler.Record([this, stg_buf, target_img = target_h,
                              st_views = std::move(storage_views),
                              sp_views = std::move(sampled_views), w, h,
                              levels](vk::CommandBuffer cmdbuf) {
                const auto all = vk::PipelineStageFlagBits2::eAllCommands;
                RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                                   vk::ImageLayout::eUndefined, all,
                                   vk::AccessFlagBits2::eNone,
                                   vk::ImageLayout::eTransferDstOptimal,
                                   vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferWrite, 0u, 1u);
                const vk::BufferImageCopy region{
                    .bufferOffset = 0u,
                    .bufferRowLength = 0u,
                    .bufferImageHeight = 0u,
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                    .imageOffset = {0, 0, 0},
                    .imageExtent = {w, h, 1u},
                };
                cmdbuf.copyBufferToImage(stg_buf, target_img,
                                         vk::ImageLayout::eTransferDstOptimal, region);
                RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                                   vk::ImageLayout::eTransferDstOptimal,
                                   vk::PipelineStageFlagBits2::eTransfer,
                                   vk::AccessFlagBits2::eTransferWrite,
                                   vk::ImageLayout::eShaderReadOnlyOptimal,
                                   vk::PipelineStageFlagBits2::eComputeShader |
                                       vk::PipelineStageFlagBits2::eFragmentShader,
                                   vk::AccessFlagBits2::eShaderRead, 0u, 1u);
                if (levels > 1u) {
                    RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                                       vk::ImageLayout::eUndefined, all,
                                       vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderWrite, 1u, levels - 1u);
                }
                RecordMipPyramid(cmdbuf, target_img, st_views, sp_views, w, h, levels,
                                 /*mip0_already_read_only=*/true);
            });
            scheduler.DeferOperation([allocator = instance.GetAllocator(), stg_buf, stg_alloc]() {
                vmaDestroyBuffer(allocator, stg_buf, stg_alloc);
            });
            std::scoped_lock lk{cache_mutex};
            cached_profile_slots[slot_idx].last_used_tick = scheduler.CurrentTick();
        } else {
            std::scoped_lock lk{cache_mutex};
            cached_profile_slots[slot_idx].ssaa_locked = false;
            cached_profile_slots[slot_idx].cached_upload_gen = ~0u;
            out_view = VK_NULL_HANDLE;
        }
    }
    if (out_view) {
        return PortraitStudioBinding{out_view, *trilinear_sampler};
    }
    return {};
}

PortraitStudioBinding PortraitStudio::ProcessAndGetView(
    Runtime& runtime, VideoCore::Image& image, const VideoCore::ImageViewInfo& info,
    const BbPortraitRemaster::RegisteredOffscreenTarget& target) {
    if (info.type != Gcn::ImageType::Color2D || !IsSupportedColorFormat(info.format) ||
        target.kind == BbPortraitRemaster::TargetKind::RankingBody ||
        target.kind == BbPortraitRemaster::TargetKind::Unknown) {
        return {};
    }

    // Step 5 & Step 4: Load Game portraits (SYSTEX_Menu_Profile00..09).
    if (target.kind == BbPortraitRemaster::TargetKind::Profile) {
        // Step 5: Persistent disk cache hit -> upload 512x512 RGBA8 straight into dedicated
        // cached_profile_slots[slot_index] mip 0 + premul mipmaps on Frame 1 (0 ms FaceGen,
        // zero 3D offscreen draws, immune to TextureCache aliasing).
        const u32 expected_w = target.gpu_w ? target.gpu_w : image.info.size.width;
        const u32 expected_h = target.gpu_h ? target.gpu_h : image.info.size.height;
        if (const auto cached_binding =
                TryGetCachedProfileView(target, info.format, expected_w, expected_h)) {
            return cached_binding;
        }

        // Step 4: Serve locked 16x Halton SSAA result immediately, or accumulate current phase!
        vk::ImageView ssaa_out{};
        if (AccumulateProfileSample(runtime, image, info, target, ssaa_out)) {
            return PortraitStudioBinding{ssaa_out, *trilinear_sampler};
        }
        // If already locked (after HasActiveProfileBake dropped back to false), return the cached
        // 16x SSAA mipmapped view without overwriting it with a single-frame AA pass.
        {
            std::scoped_lock lk{cache_mutex};
            if (auto it = slots.find(image.image_uid);
                it != slots.end() && it->second.ssaa_locked &&
                it->second.ssaa_bake_gen == target.bake_generation &&
                it->second.src_image == image.GetImage()) {
                it->second.last_used_tick = scheduler.CurrentTick();
                it->second.last_used_second = CurrentSteadySeconds();
                const vk::ImageView view = IsSrgbFormat(info.format) ? *it->second.out_view_srgb
                                                                     : *it->second.out_view_unorm;
                return PortraitStudioBinding{view, *trilinear_sampler};
            }
        }
    }

    const TemporalMode tmode = (target.kind == BbPortraitRemaster::TargetKind::ChrMakePreview)
                                   ? ResolveChrMakeTemporalMode()
                                   : TemporalMode::Off;
    const int dlss_preset = (tmode == TemporalMode::Dlaa) ? ResolveDlssPreset() : 0;
    const EffectiveAaParams aa =
        ResolveEffectiveParams(target.kind, static_cast<u8>(tmode), dlss_preset);
    if (aa.mode == 0) {
        return {};
    }

    const u64 uid = image.image_uid;
    const u64 cur_write_tick = image.gpu_write_tick;
    const bool srgb = IsSrgbFormat(info.format);

    bool need_dispatch = false;
    bool wrote_new_frame = false;
    vk::ImageView src_view_h{};
    vk::Format src_raw_fmt{vk::Format::eUndefined};
    vk::Image target_h{};
    u32 w = 0, h = 0, levels = 1;
    std::vector<vk::ImageView> storage_views;
    std::vector<vk::ImageView> sampled_views;
    vk::ImageView out_view{};
    bool log_first = false;

    std::vector<Slot> destroy_now;
    {
        std::scoped_lock lk{cache_mutex};
        auto& slot = slots[uid];
        if (!EnsureSlotViews(slot, image, info, destroy_now)) {
            slots.erase(uid);
            return {};
        }
        has_live_slots.store(true, std::memory_order_release);
        if (slot.processed_write_tick != cur_write_tick ||
            slot.processed_settings_key != aa.key) {
            wrote_new_frame = (slot.processed_write_tick != cur_write_tick);
            slot.processed_write_tick = cur_write_tick;
            slot.processed_settings_key = aa.key;
            need_dispatch = true;
            src_view_h = *slot.src_view;
            src_raw_fmt = slot.src_format;
            target_h = vk::Image{slot.image.image};
            w = slot.width;
            h = slot.height;
            levels = slot.mip_levels;
            storage_views.reserve(levels);
            sampled_views.reserve(levels);
            for (u32 m = 0; m < levels; ++m) {
                storage_views.push_back(*slot.mip_storage_views[m]);
                sampled_views.push_back(*slot.mip_sampled_views[m]);
            }
            if (!logged_first_dispatch) {
                logged_first_dispatch = true;
                log_first = true;
            }
        }
        slot.last_used_tick = scheduler.CurrentTick();
        slot.last_used_second = CurrentSteadySeconds();
        out_view = srgb ? *slot.out_view_srgb : *slot.out_view_unorm;
    }

    if (log_first) {
        std::printf("PortraitStudio: alpha-aware AA + %u-level premul mipmaps active (%ux%u, "
                    "mode=%d, sharp=%.2f)\n",
                    levels, w, h, aa.mode, aa.sharpness);
    }

    if (!need_dispatch) {
        return PortraitStudioBinding{out_view, *trilinear_sampler};
    }

    // Step 3: Live animated Character Creation lazy temporal AA (DLAA 4 Transformer / DLAA 3 CNN /
    // Halton-16 TAA / RGSS-2 SMAA T2x) with motion-reprojected temporal alpha smoothing.
    bool ran_temporal = false;
    if (tmode != TemporalMode::Off && chr_make.depth_id) {
        auto& depth_img = texture_cache.GetImage(chr_make.depth_id);
        if (depth_img.image_uid == chr_make.depth_uid && depth_img.info.size.width == w &&
            depth_img.info.size.height == h) {
            const vk::ImageView depth_view = EnsureChrMakeDepthView(depth_img);
            const bool want_dlss = (tmode == TemporalMode::Dlaa);
            if (depth_view && EnsureChrMakeResources(w, h, want_dlss, !want_dlss)) {
                const auto now_tp = std::chrono::steady_clock::now();
                float frame_ms =
                    chr_make.has_prev_frame
                        ? std::chrono::duration<float, std::milli>(now_tp - chr_make.last_temporal_tp)
                              .count()
                        : 16.6f;
                const bool stale_gap = !chr_make.has_prev_frame || frame_ms > 500.0f;
                if (frame_ms <= 0.0f || frame_ms > 200.0f) {
                    frame_ms = 16.6f;
                }

                bool reset = chr_make.force_reset || stale_gap || !wrote_new_frame ||
                             chr_make.active_target_uid != uid || chr_make.active_mode != tmode ||
                             (want_dlss && chr_make.active_dlss_preset != dlss_preset);

                if (chr_make.pass_has_camera) {
                    if (!chr_make.cur_camera.valid || reset) {
                        chr_make.prev_camera = chr_make.pass_camera;
                    } else {
                        chr_make.prev_camera = chr_make.cur_camera;
                    }
                    chr_make.cur_camera = chr_make.pass_camera;
                } else if (!chr_make.cur_camera.valid) {
                    chr_make.cur_camera = {IdentityAffine3x4(), IdentityAffine3x4(),
                                           {1.0f, -1.0f, 1.0f, -0.1f}, false};
                    chr_make.prev_camera = chr_make.cur_camera;
                    if (!chr_make.has_prev_frame) {
                        reset = true;
                    }
                } else if (!wrote_new_frame) {
                    chr_make.prev_camera = chr_make.cur_camera;
                }

                const auto reproject =
                    (chr_make.cur_camera.valid && chr_make.prev_camera.valid)
                        ? MultiplyAffine3x4(chr_make.prev_camera.view, chr_make.cur_camera.inv_view)
                        : IdentityAffine3x4();

                scheduler.EndRendering();
                runtime.Transit(&depth_img, vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eComputeShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.Transit(&image, vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eComputeShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
                scheduler.BumpPushConstantsEpoch();

                const vk::CommandBuffer cmdbuf = scheduler.CommandBuffer();
                const auto all = vk::PipelineStageFlagBits2::eAllCommands;
                const auto rw =
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;

                // Pass A: Camera motion vectors (`camera_motion.comp`, mode = 0).
                if (!motion_dummy_u32_initialized) {
                    RecordImageBarrier(cmdbuf, vk::Image{motion_dummy_u32_image.image},
                                       vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                                       all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderRead);
                    motion_dummy_u32_initialized = true;
                }
                RecordImageBarrier(cmdbuf, vk::Image{chr_make.motion_image.image},
                                   vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                                   all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
                                   vk::PipelineStageFlagBits2::eComputeShader,
                                   vk::AccessFlagBits2::eShaderWrite);
                {
                    const CameraMotionPush cm_push{
                        .reproject = reproject,
                        .proj = chr_make.cur_camera.proj,
                        .prev_proj = chr_make.prev_camera.proj,
                        .size = {static_cast<float>(w), static_cast<float>(h)},
                        .jitter = chr_make.cur_jitter,
                        .previous_jitter = chr_make.prev_jitter,
                        .mode = 0u,
                    };
                    const vk::DescriptorImageInfo d_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = depth_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo m_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = *chr_make.motion_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo u32_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = *motion_dummy_u32_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const std::array<vk::WriteDescriptorSet, 4> writes{{
                        {.dstBinding = 0,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &d_info},
                        {.dstBinding = 1,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageImage,
                         .pImageInfo = &m_info},
                        {.dstBinding = 2,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &d_info},
                        {.dstBinding = 3,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &u32_info},
                    }};
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
                    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                                *motion_pipeline_layout, 0, writes);
                    cmdbuf.pushConstants(*motion_pipeline_layout,
                                         vk::ShaderStageFlagBits::eCompute, 0, sizeof(cm_push),
                                         &cm_push);
                    cmdbuf.dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
                }
                RecordImageBarrier(cmdbuf, vk::Image{chr_make.motion_image.image},
                                   vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                                   vk::PipelineStageFlagBits2::eComputeShader,
                                   vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral,
                                   all, vk::AccessFlagBits2::eShaderRead);

                // Pass B: Temporal RGB (NVIDIA NGX DLAA 4 / DLAA 3 OR Halton-16 / RGSS-2 TAA).
                TemporalMode actual_mode = tmode;
                vk::ImageView temporal_rgb_view{};
                if (want_dlss) {
                    Dlss* dlss = Dlss::Get();
                    const Dlss::FeatureDesc desc{w, h, w, h, 0 /*DLAA*/, false /*LDR*/,
                                                 dlss_preset};
                    RecordImageBarrier(cmdbuf, vk::Image{chr_make.dlss_out_image.image},
                                       vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                                       all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
                                       all, rw);
                    bool dlss_ok = (dlss && dlss->Available());
                    if (dlss_ok && !dlss->HasFeature(desc)) {
                        scheduler.WaitSubmittedWork();
                        dlss->ReleaseFeature();
                        dlss_ok = dlss->CreateFeature(cmdbuf, desc);
                        if (dlss_ok) {
                            chr_make.owns_dlss_feature = true;
                            chr_make.owned_dlss_desc = desc;
                            reset = true;
                        }
                    }
                    if (dlss_ok) {
                        const float sign = BbToggle::Disabled(1u << 26) ? -1.0f : 1.0f;
                        dlss_ok = dlss->Evaluate(
                            cmdbuf,
                            {
                                .color = {image.GetImage(), src_view_h, src_raw_fmt,
                                          vk::ImageAspectFlagBits::eColor, w, h},
                                .depth = {depth_img.GetImage(), depth_view,
                                          depth_img.info.pixel_format,
                                          vk::ImageAspectFlagBits::eDepth, w, h},
                                .motion = {vk::Image{chr_make.motion_image.image},
                                           *chr_make.motion_view, vk::Format::eR16G16Sfloat,
                                           vk::ImageAspectFlagBits::eColor, w, h},
                                .output = {vk::Image{chr_make.dlss_out_image.image},
                                           *chr_make.dlss_out_view,
                                           vk::Format::eR16G16B16A16Sfloat,
                                           vk::ImageAspectFlagBits::eColor, w, h},
                                .jitter_x = sign * chr_make.cur_jitter[0],
                                .jitter_y = sign * chr_make.cur_jitter[1],
                                .reset = reset,
                                .frame_ms = frame_ms,
                                .sharpness = 0.0f,
                            });
                    }
                    if (dlss_ok) {
                        RecordImageBarrier(cmdbuf, vk::Image{chr_make.dlss_out_image.image},
                                           vk::ImageAspectFlagBits::eColor,
                                           vk::ImageLayout::eGeneral, all,
                                           vk::AccessFlagBits2::eShaderWrite,
                                           vk::ImageLayout::eGeneral,
                                           vk::PipelineStageFlagBits2::eComputeShader,
                                           vk::AccessFlagBits2::eShaderRead);
                        temporal_rgb_view = *chr_make.dlss_out_view;
                    } else {
                        std::printf("PortraitStudio: ChrMakePreview DLAA fallback -> studio TAA "
                                    "(%ux%u)\n",
                                    w, h);
                        dlss_failed.store(true, std::memory_order_relaxed);
                        actual_mode = TemporalMode::Taa;
                        reset = true;
                        EnsureChrMakeResources(w, h, false, true);
                    }
                }

                if (!temporal_rgb_view && chr_make.taa_history[0] && chr_make.taa_history[1]) {
                    const u32 prev_idx = chr_make.taa_ping;
                    const u32 next_idx = prev_idx ^ 1u;
                    RecordImageBarrier(cmdbuf, vk::Image{chr_make.taa_history[next_idx].image},
                                       vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                                       all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderWrite);

                    const bool is_t2x = (actual_mode == TemporalMode::SmaaT2x);
                    const TaaPushConstants taa_push{
                        .size = {static_cast<float>(w), static_cast<float>(h)},
                        .jitter = chr_make.cur_jitter,
                        .reset_history = reset ? 1u : 0u,
                        .blend_min = is_t2x ? 0.25f : 0.09f,
                        .blend_max = is_t2x ? 0.60f : 0.50f,
                        .pad0 = 0.0f,
                    };
                    const vk::DescriptorImageInfo c_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = src_view_h,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo d_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = depth_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo m_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = *chr_make.motion_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo h_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = reset ? src_view_h : *chr_make.taa_views[prev_idx],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo out_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = *chr_make.taa_views[next_idx],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const std::array<vk::WriteDescriptorSet, 5> writes{{
                        {.dstBinding = 0,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &c_info},
                        {.dstBinding = 1,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &d_info},
                        {.dstBinding = 2,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &m_info},
                        {.dstBinding = 3,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &h_info},
                        {.dstBinding = 4,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageImage,
                         .pImageInfo = &out_info},
                    }};
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *taa_pipeline);
                    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                                *taa_pipeline_layout, 0, writes);
                    cmdbuf.pushConstants(*taa_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                         sizeof(taa_push), &taa_push);
                    cmdbuf.dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

                    RecordImageBarrier(cmdbuf, vk::Image{chr_make.taa_history[next_idx].image},
                                       vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderRead);
                    chr_make.taa_ping = next_idx;
                    temporal_rgb_view = *chr_make.taa_views[next_idx];
                }

                if (temporal_rgb_view) {
                    // Pass C: Alpha-preserving merge + temporal alpha smoothing + interior RCAS.
                    const u32 a_prev = chr_make.alpha_ping;
                    const u32 a_next = a_prev ^ 1u;
                    RecordImageBarrier(cmdbuf, target_h, vk::ImageAspectFlagBits::eColor,
                                       vk::ImageLayout::eUndefined, all,
                                       vk::AccessFlagBits2::eShaderRead |
                                           vk::AccessFlagBits2::eShaderWrite,
                                       vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderWrite, 0u, levels);
                    RecordImageBarrier(cmdbuf, vk::Image{chr_make.alpha_history[a_next].image},
                                       vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
                                       all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderWrite);

                    const AlphaMergePushConstants merge_push{
                        .metrics = {1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h),
                                    static_cast<float>(w), static_cast<float>(h)},
                        .params = {aa.sharpness, 0.85f, 0.04f,
                                   (actual_mode == TemporalMode::SmaaT2x) ? 0.30f : 0.16f},
                        .jitter_info = {chr_make.cur_jitter[0], chr_make.cur_jitter[1],
                                        reset ? 1.0f : 0.0f, 0.0f},
                    };
                    const vk::DescriptorImageInfo t_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = temporal_rgb_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo r_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = src_view_h,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo m_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = *chr_make.motion_view,
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo pa_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = reset ? src_view_h : *chr_make.alpha_views[a_prev],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo dst_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = storage_views[0],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const vk::DescriptorImageInfo na_info{
                        .sampler = VK_NULL_HANDLE,
                        .imageView = *chr_make.alpha_views[a_next],
                        .imageLayout = vk::ImageLayout::eGeneral,
                    };
                    const std::array<vk::WriteDescriptorSet, 6> writes{{
                        {.dstBinding = 0,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &t_info},
                        {.dstBinding = 1,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &r_info},
                        {.dstBinding = 2,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &m_info},
                        {.dstBinding = 3,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &pa_info},
                        {.dstBinding = 4,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageImage,
                         .pImageInfo = &dst_info},
                        {.dstBinding = 5,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageImage,
                         .pImageInfo = &na_info},
                    }};
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *alpha_merge_pipeline);
                    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                                *alpha_merge_pipeline_layout, 0, writes);
                    cmdbuf.pushConstants(*alpha_merge_pipeline_layout,
                                         vk::ShaderStageFlagBits::eCompute, 0, sizeof(merge_push),
                                         &merge_push);
                    cmdbuf.dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);

                    RecordImageBarrier(cmdbuf, vk::Image{chr_make.alpha_history[a_next].image},
                                       vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderRead);
                    chr_make.alpha_ping = a_next;

                    // Pass D: Premultiplied-alpha mipmap pyramid (levels 1 .. levels-1).
                    RecordMipPyramid(cmdbuf, target_h, storage_views, sampled_views, w, h, levels);

                    // Advance jitter strictly once per newly rendered frame.
                    if (wrote_new_frame) {
                        chr_make.prev_jitter = chr_make.cur_jitter;
                        if (actual_mode == TemporalMode::SmaaT2x) {
                            chr_make.jitter_index = (chr_make.jitter_index % 2u) + 1u;
                            chr_make.cur_jitter = (chr_make.jitter_index == 1u)
                                                      ? std::array<float, 2>{-0.25f, -0.25f}
                                                      : std::array<float, 2>{+0.25f, +0.25f};
                        } else {
                            chr_make.jitter_index = (chr_make.jitter_index % 16u) + 1u;
                            chr_make.cur_jitter = {Halton(chr_make.jitter_index, 2u) - 0.5f,
                                                   Halton(chr_make.jitter_index, 3u) - 0.5f};
                        }
                        chr_make.pass_has_camera = false;
                    }
                    chr_make.has_prev_frame = true;
                    chr_make.force_reset = false;
                    chr_make.active_target_uid = uid;
                    chr_make.active_mode = actual_mode;
                    chr_make.active_dlss_preset = dlss_preset;
                    chr_make.last_temporal_tp = now_tp;
                    chr_make.last_used_tick = scheduler.CurrentTick();
                    chr_make.last_used_second = CurrentSteadySeconds();
                    ran_temporal = true;

                    const int mode_sig = (static_cast<int>(actual_mode) << 8) | (dlss_preset & 0xFF);
                    if (chr_make.logged_mode_sig != mode_sig) {
                        chr_make.logged_mode_sig = mode_sig;
                        const char* name =
                            actual_mode == TemporalMode::Dlaa
                                ? (dlss_preset == 6 ? "DLAA 3 CNN (Preset 6)"
                                                    : "DLAA 4 Transformer")
                                : (actual_mode == TemporalMode::SmaaT2x ? "SMAA T2x (RGSS-2)"
                                                                        : "Studio TAA (Halton-16)");
                        std::printf("PortraitStudio: ChrMakePreview live %s active (%ux%u, "
                                    "preset=%d, sharp=%.2f)\n",
                                    name, w, h, dlss_preset, aa.sharpness);
                    }
                }
            }
        }
    }

    if (!ran_temporal) {
        // Step 2 path: Alpha-aware FXAA 3.11 / Studio HQ 16-step morphological AA + premul mipmaps.
        scheduler.EndRendering();
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
        scheduler.BumpPushConstantsEpoch();

        const AaPushConstants aa_push{
            .rcp_w = 1.0f / static_cast<float>(w),
            .rcp_h = 1.0f / static_cast<float>(h),
            .width = static_cast<float>(w),
            .height = static_cast<float>(h),
            .mode = static_cast<float>(aa.mode),
            .sharpness = aa.sharpness,
            .subpix = aa.subpix,
            .edge_thresh = aa.edge_thresh,
        };

        scheduler.Record([this, aa_pipe = *aa_pipeline, aa_layout = *aa_pipeline_layout,
                          src_view = src_view_h, target_img = target_h,
                          st_views = std::move(storage_views), sp_views = std::move(sampled_views),
                          w, h, levels, aa_push](vk::CommandBuffer cmdbuf) {
            RecordImageBarrier(cmdbuf, target_img, vk::ImageAspectFlagBits::eColor,
                               vk::ImageLayout::eUndefined,
                               vk::PipelineStageFlagBits2::eAllCommands,
                               vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                               vk::ImageLayout::eGeneral,
                               vk::PipelineStageFlagBits2::eComputeShader,
                               vk::AccessFlagBits2::eShaderWrite, 0u, levels);

            // Pass 1: Alpha-aware AA + interior RCAS into mip 0.
            {
                const vk::DescriptorImageInfo src_info{
                    .sampler = VK_NULL_HANDLE,
                    .imageView = src_view,
                    .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                };
                const vk::DescriptorImageInfo dst_info{
                    .sampler = VK_NULL_HANDLE,
                    .imageView = st_views[0],
                    .imageLayout = vk::ImageLayout::eGeneral,
                };
                const std::array<vk::WriteDescriptorSet, 2> writes{{
                    {.dstBinding = 0,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eSampledImage,
                     .pImageInfo = &src_info},
                    {.dstBinding = 1,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage,
                     .pImageInfo = &dst_info},
                }};
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, aa_pipe);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, aa_layout, 0, writes);
                cmdbuf.pushConstants(aa_layout, vk::ShaderStageFlagBits::eCompute, 0,
                                     sizeof(aa_push), &aa_push);
                cmdbuf.dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
            }

            // Pass 2: Premultiplied-alpha mipmap pyramid (levels 1 .. levels-1).
            RecordMipPyramid(cmdbuf, target_img, st_views, sp_views, w, h, levels);
        });
    }

    std::scoped_lock lk{cache_mutex};
    if (auto it = slots.find(uid); it != slots.end()) {
        it->second.last_used_tick = scheduler.CurrentTick();
    }

    return PortraitStudioBinding{out_view, *trilinear_sampler};
}

} // namespace Vulkan

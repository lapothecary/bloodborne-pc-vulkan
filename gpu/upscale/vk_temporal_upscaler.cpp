// SPDX-License-Identifier: GPL-2.0-or-later
#include "upscale/vk_temporal_upscaler.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_native_postfx.h"
#include "upscale/motion_history.h"
#include "upscale/vk_scene_resolution.h"
#include "upscale/ui_composition.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <string>

#include <vk_mem_alloc.h>

#include "bbport_guest_hooks.h"
#include "game_profile.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "ffx_vk_portable.h"
#include "bbgpu/shaders/upscale_merge_comp.h"
#include "bbgpu/shaders/upscale_debug_comp.h"
#include "bbgpu/shaders/upscale_debug_ldr_comp.h"
#include "bbgpu/shaders/upscale_reactive_comp.h"
#include "bbgpu/shaders/taa_comp.h"
#include "bbgpu/shaders/taa_sharpen_comp.h"
#include "bbgpu/shaders/taa_sharpen_ldr_comp.h"
#include "bbgpu/shaders/taa_sharpen_ldr_in_comp.h"
#include "bbgpu/shaders/fsr4_decode_comp.h"
#include "bbgpu/shaders/fsr4_encode_comp.h"
#include "bbgpu/shaders/fsr4_reactive_comp.h"
#include "bbgpu/shaders/dlss_rr_guide_prep_comp.h"
#include "vulkan/shader_module.h"
#include "upscale/vk_camera_motion.h"
#include "upscale/fsr411/fsr411.h"
#include "upscale/vk_frame_generation.h"
#include "upscale/vk_smaa.h"
#include "render/vk_frame_capture.h"
#include "vulkan/instance.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "textures/texture_cache.h"

namespace Vulkan {

namespace {

FfxVkPortableImage Describe(vk::Image image, vk::Format format, u32 width, u32 height,
                            vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect,
                            FfxVkPortableResourceState state) {
    FfxVkPortableImage out{};
    out.structSize = sizeof(out);
    out.image = image;
    out.format = static_cast<VkFormat>(format);
    out.extent = {width, height};
    out.mipCount = 1;
    out.arrayLayers = 1;
    out.usage = static_cast<VkImageUsageFlags>(usage);
    out.aspect = static_cast<VkImageAspectFlags>(aspect);
    out.state = state;
    return out;
}

/// bbport: BB_DUMP_TRIGGER=<file> BB_DUMP_DIR=<dir> (default out/dump): creating the file dumps
/// the upscaler's images of the next BB_DUMP_FRAMES (8) frames as raw files
/// <dir>/fNNN_<name>_<w>x<h>_<format>.raw, for checking temporal stability offline.
/// Returns the frame number to dump, or -1.
int DumpFrame() {
    static const char* trigger = std::getenv("BB_DUMP_TRIGGER");
    static int remaining = 0, index = 0, polls = 0;
    if (!trigger) {
        return -1;
    }
    // BB_DUMP_EVERY=1: every frame while the trigger file exists (the file is left in place).
    static const bool every = std::getenv("BB_DUMP_EVERY") != nullptr;
    if (every) {
        if (std::filesystem::exists(trigger)) {
            std::printf("Dump frame %d: GPU frame %llu\n", index,
                        (unsigned long long)BbStats::gpu_frames.load(std::memory_order_relaxed));
            return index++;
        }
        return -1;
    }
    if (remaining == 0) {
        if (++polls % 30 != 0 || std::remove(trigger) != 0) {
            return -1;
        }
        const char* frames = std::getenv("BB_DUMP_FRAMES");
        remaining = frames ? std::max(1, std::atoi(frames)) : 8;
        index = 0;
    }
    --remaining;
    return index++;
}

struct DumpImage {
    vk::Image image; ///< in layout General
    u32 width, height, bytes_per_pixel;
    const char* name;
    const char* format;
    vk::ImageAspectFlagBits aspect = vk::ImageAspectFlagBits::eColor;
};

/// Copies `images` into host buffers after the commands recorded so far and writes them to
/// files once the GPU is done.
void DumpImages(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                int frame, std::initializer_list<DumpImage> images) {
    static const std::string dir = [] {
        const char* env = std::getenv("BB_DUMP_DIR");
        return std::string{env && env[0] ? env : "out/dump"};
    }();
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    for (const auto& image : images) {
        // BB_DUMP_ONLY=name,name: only those images.
        static const char* only = std::getenv("BB_DUMP_ONLY");
        if (only && !std::strstr(only, image.name)) {
            continue;
        }
        const VkDeviceSize size = VkDeviceSize(image.width) * image.height * image.bytes_per_pixel;
        const VkBufferCreateInfo buffer_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        };
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        };
        VkBuffer buffer{};
        VmaAllocation allocation{};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                            &info) != VK_SUCCESS) {
            std::printf("Dump: no host memory for %s\n", image.name);
            continue;
        }
        const vk::BufferImageCopy region{
            .imageSubresource = {image.aspect, 0, 0, 1},
            .imageExtent = {image.width, image.height, 1},
        };
        cmdbuf.copyImageToBuffer(image.image, vk::ImageLayout::eGeneral, buffer, region);
        char path[512];
        std::snprintf(path, sizeof(path), "%s/f%03d_%s_%ux%u_%s.raw", dir.c_str(), frame,
                      image.name, image.width, image.height, image.format);
        scheduler.DeferPriorityOperation(
            [allocator = instance.GetAllocator(), buffer, allocation, info, size,
             file = std::string{path}] {
                vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
                if (FILE* f = std::fopen(file.c_str(), "wb")) {
                    std::fwrite(info.pMappedData, 1, size, f);
                    std::fclose(f);
                }
                vmaDestroyBuffer(allocator, buffer, allocation);
            });
    }
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eNone,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    std::printf("Dump: frame %d -> %s\n", frame, dir.c_str());
}

void PrintIssues(const char* what, u64 issues) {
    std::printf("Upscaler: %s invalid:", what);
    for (u32 bit = 0; bit < 64; ++bit) {
        if (issues & (1ull << bit)) {
            std::printf(" %s", ffxVkPortableValidationIssueName(1ull << bit));
        }
    }
    std::printf("\n");
}

} // namespace

void DumpRaw(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
             vk::Image image, u32 width, u32 height, u32 bytes_per_texel, int index, const char* name,
             const char* format) {
    DumpImages(instance, scheduler, cmdbuf, index, {{image, width, height, bytes_per_texel, name, format}});
}

void DumpPresented(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                   vk::Image image, u32 width, u32 height, vk::Format format, int index,
                   const char* name) {
    const bool bgra = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
    DumpImages(instance, scheduler, cmdbuf, index, {{image, width, height, 4, name, bgra ? "bgra" : "rgba"}});
}

void DumpFinalFrameIfDue(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                         vk::Image image, u32 width, u32 height, vk::Format format) {
    static const char* trigger = std::getenv("BB_FINAL_DUMP_TRIGGER");
    static int index = 0;
    if (!trigger || std::remove(trigger) != 0) {
        return;
    }
    std::printf("Final dump %d: GPU frame %llu\n", index,
                (unsigned long long)BbStats::gpu_frames.load(std::memory_order_relaxed));
    const bool bgra = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
    DumpImages(instance, scheduler, cmdbuf, index++,
               {{image, width, height, 4, "final", bgra ? "bgra" : "rgba"}});
}

TemporalUpscaler::TemporalUpscaler(const Instance& instance_, Scheduler& scheduler_,
                                   VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                                   CameraMotion& camera_motion_, SceneTargets& scene_targets_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, camera_motion{camera_motion_}, scene_targets{scene_targets_} {
    // Reject unsupported or missing-asset upscalers before allocating resources or recording a frame.
    const char* fsr411_dir_env = std::getenv("BB_FSR411_DIR");
    const std::string fsr411_dir =
        (fsr411_dir_env && fsr411_dir_env[0]) ? fsr411_dir_env : "fsr4_411";
    const Fsr411::Features fsr411_feat{
        .fp8_matrices = instance.IsFsr411Fp8Supported(),
        .fp16_matrices = instance.IsFsr411MatrixSupported(),
    };
    const bool fsr411_ready =
        instance.IsFsr411Supported() && Fsr411::AssetsAvailable(fsr411_dir, fsr411_feat);
    BbSettings::ConfigureUpscalerSupport(instance.IsFsr4Int8Supported(), fsr411_ready);
    fsr4 = std::make_unique<Fsr4Upscaler>(instance, scheduler);
    frame_generation = std::make_unique<FrameGeneration>(instance, scheduler);
    {
        const Dlss* dlss = Dlss::Get();
        if (dlss && dlss->EligibleForBoot()) {
            // Non-blocking boot: `bb:DlssInit` finishes NGX init asynchronously in ~590 ms
            // (well before the first 3D frame) and updates `ConfigureDlssSupport` if NGX fails.
            BbSettings::ConfigureDlssSupport(true, "");
        } else {
            static std::string problem;
            problem = !dlss ? "the DLSS bridge and NVIDIA's DLSS library are not installed"
                            : dlss->Problem();
            BbSettings::ConfigureDlssSupport(false, problem.c_str());
        }
    }
    // Available unless BB_UPSCALER=none; on/off and the parameters are the menu's settings.
    const char* env = std::getenv("BB_UPSCALER");
    enabled = !(env && std::strcmp(env, "none") == 0);
    if (const char* hash = std::getenv("BB_UPSCALE_BEFORE_CS")) {
        trigger_hash = std::strtoull(hash, nullptr, 16);
    }
    if (const char* hash = std::getenv("BB_UI_TRIGGER_VS")) {
        ui_trigger_vs = std::strtoull(hash, nullptr, 16);
    }
    if (const char* res = std::getenv("BB_OUTPUT_RES")) {
        u32 w = 0, h = 0;
        if (std::sscanf(res, "%ux%u", &w, &h) == 2 && w && h) {
            target_width = w;
            target_height = h;
        }
    }
    // Explicit resolution overrides retain the old compatibility path. Normal presets
    // keep guest allocations/UI native and change only host raster targets at frame boundaries.
    scaled_session = std::getenv("BB_RENDER_RES") && std::getenv("BB_RENDER_RES")[0];
    render_width = 1920;
    render_height = 1080;
    if (const char* res = std::getenv("BB_RENDER_RES")) {
        u32 w = 0, h = 0;
        if (std::sscanf(res, "%ux%u", &w, &h) == 2 && w && h) {
            render_width = w;
            render_height = h;
        }
    }
    scene_targets.SetBaseSize({render_width, render_height});
    // Scene depth copied into the output-size UI depth by a blit (depth aspect).
    const auto features = instance.GetPhysicalDevice()
                              .getFormatProperties(vk::Format::eD32SfloatS8Uint)
                              .optimalTilingFeatures;
    depth_blit = (features & vk::FormatFeatureFlagBits::eBlitSrc) &&
                 (features & vk::FormatFeatureFlagBits::eBlitDst);
    if (enabled && !instance.IsStorageImageWriteWithoutFormatEnabled()) {
        std::printf("Upscaler: shaderStorageImageWriteWithoutFormat unsupported, FSR 3 off\n");
        enabled = false;
    }
    if (enabled) {
        std::printf("Upscaler: FSR 3.1 available (%s) on scene color before compute shader "
                    "%016llx\n",
                    BbSettings::Get().upscaler != BbSettings::UpscalerOff ? "on" : "off",
                    static_cast<unsigned long long>(trigger_hash));
    }
    const bool init_jitter = Active() && BbSettings::Get().jitter && !BbToggle::Disabled(1u << 25);
    const u32 init_phases =
        Scaled() ? Motion::JitterPhases(render_width, target_width)
                 : Motion::JitterPhases(scene_targets.Size().width
                                            ? scene_targets.Size().width
                                            : render_width,
                                        1920);
    mt_jitter_state.store((u64(std::min(init_phases, 0x7FFFu)) << 48) |
                              (init_jitter ? (1ull << 63) : 0ull),
                          std::memory_order_relaxed);
}

TemporalUpscaler::~TemporalUpscaler() {
    if (resources_ready || extra_sharpen_image || extra_sharpen_ldr_image || rr_diff_albedo_image) {
        scheduler.Finish();
    }
    ReleaseDlssRrGuideResources(/*wait_idle=*/false);
    if (context) {
        scheduler.Finish();
        ffxVkPortableUpscaleContextDestroy(context);
    }
}

bool TemporalUpscaler::Active() const {
    // Toggle 1 << 24 switches it off at run time (A/B); history restarts after.
    const int up = BbSettings::EffectiveUpscaler();
    return enabled && !failed && !taa_size_fallback &&
           (up == BbSettings::UpscalerFsr3 ||
            BbSettings::IsFsr4(up) ||
            up == BbSettings::UpscalerTaa ||
            up == BbSettings::UpscalerDlss) &&
           !BbToggle::Disabled(1u << 24);
}

bool TemporalUpscaler::ReactiveOn() const {
    // FSR 4 takes no reactive mask itself (blended afterwards by RecordFsr4Reactive).
    // DLSS takes no reactive mask. FSR 3.1 and native TAA/TAAU consume reactive_view directly.
    return BbSettings::Get().reactive && !BbToggle::Disabled(1u << 27) && !UseDlss();
}

void TemporalUpscaler::RecordFsr4Reactive(vk::CommandBuffer cmdbuf, vk::ImageView color, u32 w,
                                          u32 h, u32 ow, u32 oh) {
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const vk::MemoryBarrier2 before{
        .srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const vk::DescriptorImageInfo current{.sampler = *fsr4_linear_sampler, .imageView = color,
                                          .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo mask{.sampler = *fsr4_linear_sampler, .imageView = *reactive_view,
                                       .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo out{.imageView = *output_view,
                                      .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 3> writes{{
        {.dstBinding = 0, .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &current},
        {.dstBinding = 1, .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &mask},
        {.dstBinding = 2, .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &out},
    }};
    const std::array<float, 5> push{float(w), float(h), jitter[0], jitter[1], 1.0f};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fsr4_reactive_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *fsr4_reactive_pipeline_layout, 0,
                                writes);
    cmdbuf.pushConstants(*fsr4_reactive_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), push.data());
    cmdbuf.dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = all,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}

void TemporalUpscaler::OnSceneColor(VideoCore::ImageId color) {
    scene_color = color;
}

namespace {
std::atomic<u32> g_mt_guest_flips_submitted{0};
std::atomic<u32> g_mt_stage_b_flips_retired{0};

constexpr u64 PackMtJitterState(u32 eff_flips, u32 jitter_idx, u32 phases,
                                bool jitter_on) noexcept {
    return u64(eff_flips) | (u64(jitter_idx & 0xFFFFu) << 32) |
           (u64(std::min(phases, 0x7FFFu)) << 48) | (jitter_on ? (1ull << 63) : 0ull);
}

float Halton(u32 index, u32 base) {
    float f = 1.0f, result = 0.0f;
    for (u32 i = index; i > 0; i /= base) {
        f /= float(base);
        result += f * float(i % base);
    }
    return result;
}
} // namespace

void TemporalUpscaler::NoteGuestFlipSubmittedForMt() noexcept {
    g_mt_guest_flips_submitted.fetch_add(1u, std::memory_order_release);
}

u32 TemporalUpscaler::GuestFlipsSubmittedForMt() noexcept {
    return g_mt_guest_flips_submitted.load(std::memory_order_acquire);
}

u32 TemporalUpscaler::StageBFlipsRetiredForMt() noexcept {
    return g_mt_stage_b_flips_retired.load(std::memory_order_acquire);
}

void TemporalUpscaler::OnStageBFlipRetiredForMt() noexcept {
    ++stage_b_flips_retired;
    g_mt_stage_b_flips_retired.store(stage_b_flips_retired, std::memory_order_release);
    if (!flip_frame_started) {
        const u64 prev = mt_jitter_state.load(std::memory_order_relaxed);
        mt_jitter_state.store((prev & ~0xFFFF'FFFFull) | u64(stage_b_flips_retired),
                              std::memory_order_release);
    }
    flip_frame_started = false;
}

std::array<float, 2> TemporalUpscaler::MtJitterForGuestFrame() const noexcept {
    if (!enabled) {
        return {};
    }
    const u32 guest_flips = GuestFlipsSubmittedForMt();
    const u64 s = mt_jitter_state.load(std::memory_order_acquire);
    if ((s & (1ull << 63)) == 0ull) {
        return {};
    }
    const u32 eff = static_cast<u32>(s & 0xFFFF'FFFFull);
    const u32 j_idx = static_cast<u32>((s >> 32) & 0xFFFFu);
    const u32 phases = static_cast<u32>((s >> 48) & 0x7FFFu);
    if (phases == 0u) {
        return {};
    }
    const u32 delta = (guest_flips > eff) ? (guest_flips - eff) : 0u;
    if (j_idx == 0u && delta == 0u) {
        return {};
    }
    const u32 idx =
        (j_idx == 0u) ? ((delta - 1u) % phases + 1u) : ((j_idx - 1u + delta) % phases + 1u);
    if (phases == 2u) {
        // SMAA T2x 2-phase diagonal RGSS subpixel jitter (synchronized with subsampleIndices 1/2).
        return (idx == 1u) ? std::array<float, 2>{-0.25f, -0.25f}
                           : std::array<float, 2>{+0.25f, +0.25f};
    }
    return {Halton(idx, 2) - 0.5f, Halton(idx, 3) - 0.5f};
}

bool TemporalUpscaler::ReducedScene(const VideoCore::Image& color) const {
    return scene_targets.Reduced() && scene_targets.EligibleScene(color);
}

bool TemporalUpscaler::IsReducedSceneTarget(const VideoCore::Image& image) const {
    return ReducedScene(image);
}

TemporalUpscaler::ReducedAttachment TemporalUpscaler::AcquireReducedColorAttachment(
    VideoCore::ImageId id, const VideoCore::ImageViewInfo& info, bool discard_contents) {
    if (!id || !scene_targets.Reduced()) {
        return {};
    }
    const auto& img = texture_cache.GetImage(id);
    if (!scene_targets.EligibleScene(img)) {
        return {};
    }
    const auto tgt = scene_targets.Attachment(id, info, discard_contents);
    const auto sz = scene_targets.Size();
    return {tgt.image, tgt.view, tgt.layout, vk::Extent2D{sz.width, sz.height}};
}

bool TemporalUpscaler::RasterScaling() const {
    return scene_targets.Reduced() && !done_this_frame;
}

bool TemporalUpscaler::OnFrameStart() {
    // bbport: BB_PRESET_FILE=<file> holding "preset [output [upscaler [aspect [aa_mode]]]]"
    // numbers, read about once a second: switches them like the menu does (scripted live tests).
    static const char* preset_file = std::getenv("BB_PRESET_FILE");
    if (preset_file && ++preset_file_frames % 64 == 0) {
        if (FILE* f = std::fopen(preset_file, "r")) {
            int value = 0;
            int output = -1;
            int provider = -1;
            int aspect = -1;
            int aa_req = -1;
            const int fields =
                std::fscanf(f, "%d %d %d %d %d", &value, &output, &provider, &aspect, &aa_req);
            if (fields >= 1 && value >= 0 &&
                value < BbSettings::PresetCount) {
                BbSettings::Get().preset.store(value);
            }
            // A fourth number: the aspect ratio (BbSettings::Aspect), before the output's number.
            if (fields >= 4 && aspect >= 0 && aspect < BbSettings::AspectCount) {
                BbSettings::Get().aspect.store(aspect);
            }
            // The output: its number in the current aspect ratio's list.
            const auto outputs = BbSettings::Outputs(BbSettings::Get().aspect);
            if (fields >= 2 && output >= 0 && output < outputs.count) {
                BbSettings::Get().output_res.store(BbSettings::PackSize(outputs.sizes[output]));
            }
            if (fields >= 3 && provider >= 0 && provider < BbSettings::UpscalerCount) {
                BbSettings::Get().upscaler.store(provider);
            }
            if (fields >= 5 && aa_req >= 0 && aa_req < BbSettings::AaCount) {
                BbSettings::Get().aa_mode.store(aa_req);
            }
            std::fclose(f);
        }
    }
    const auto& settings = BbSettings::Get();
    // The guest's startup resolution patch remains in effect until restart. Keep the FSR
    // model at the applied preset while the menu saves the requested one for run.sh.
    const int preset = BbSettings::RenderPreset();
    const int upscaler = BbSettings::EffectiveUpscaler();
    const int aa_mode = settings.aa_mode.load(std::memory_order_relaxed);
    if (applied_preset != preset || upscaler == BbSettings::UpscalerOff) failed = false;
    if (dispatch_failed.exchange(false, std::memory_order_relaxed)) {
        failed = true;
    }
    const int dlss_preset = [&] {
        const int p = settings.dlss_preset.load();
        if (settings.upscaler.load() == BbSettings::UpscalerOff) {
            const int aa = settings.aa_mode.load();
            if (aa == BbSettings::AaDlaaCnn) return 6;
            if (aa == BbSettings::AaDlaa) return 11;
        }
        return p;
    }();
    auto output_size = BbSettings::CurrentOutput();
    if (!Game::CameraAspect() && output_size.width * 9 != output_size.height * 16) {
        // A game whose camera keeps 16:9: its picture at that shape, as high (wide) as the output
        // allows; the presenter puts it in the middle.
        if (output_size.width * 9 > output_size.height * 16) {
            output_size.width = int(std::lround(output_size.height * 16 / 9.0 / 2)) * 2;
        } else {
            output_size.height = int(std::lround(output_size.width * 9 / 16.0 / 2)) * 2;
        }
    }
    const u32 output = BbSettings::PackSize(output_size);
    const bool output_changed = applied_output != output;
    if (output_changed) {
        target_width = u32(output_size.width);
        target_height = u32(output_size.height);
        std::printf("Output resolution: %ux%u (live)\n", target_width, target_height);
        failed = false;
        fsr4_failed = false;
        dlss_failed = false;
        dlss_rr_failed = false;
        taa_size_fallback = false;
        taa_fallback_logged = false;
    }
    if (applied_upscaler != upscaler || applied_aa_mode != aa_mode) {
        taa_size_fallback = false;
        taa_fallback_logged = false;
    }
    // Native TAA/TAAU supports both 1:1 native AA (w == ow && h == oh) and temporal upsampling
    // (w <= ow && h <= oh, e.g. live 1440p -> 4K/5K or BB_RENDER_RES < output). Only fall back to
    // SMAA T2x if a fixed-render session ever forces downsampling (render > output).
    if (upscaler == BbSettings::UpscalerTaa && scaled_session) {
        const auto base = scene_targets.BaseSize();
        const bool downsampling_fixed =
            base.width > 0 && base.height > 0 && BbSettings::FixedRenderSession() &&
            (base.width > target_width || base.height > target_height);
        if (downsampling_fixed) {
            taa_size_fallback = true;
            if (!taa_fallback_logged) {
                taa_fallback_logged = true;
                std::printf("TAA: fixed render %ux%u exceeds output %ux%u — falling back to "
                            "SMAA T2x\n",
                            base.width, base.height, target_width, target_height);
            }
        }
    }
    const bool active = Active();
    const bool smaa_t2x_active =
        !active && settings.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff &&
        (aa_mode == BbSettings::AaSmaaT2x || (aa_mode == BbSettings::AaTaa && taa_size_fallback));
    const bool jitter_on =
        (active || smaa_t2x_active) && settings.jitter && !BbToggle::Disabled(1u << 25);
    // The game's camera and HUD markers follow the output's aspect ratio (bbport_guest_hooks).
    if (const float aspect = enabled ? float(target_width) / float(target_height) : 16.0f / 9.0f;
        aspect != applied_aspect) {
        applied_aspect = aspect;
        BbGuestHooks::SetDisplayAspect(aspect);
    }
    const bool changed = output_changed || applied_preset != preset || active != last_active ||
                         jitter_on != last_jitter || applied_upscaler != upscaler ||
                         applied_dlss_preset != dlss_preset || applied_aa_mode != aa_mode;
    if (applied_upscaler != upscaler || (output_changed && BbSettings::IsFsr4(upscaler))) {
        // A failed provider keeps a fatal flag internally; a user retry gets a fresh context, and
        // so does another output (one it could not do, 7680x2160, must not keep it off at 2560x1080).
        scheduler.Finish();
        fsr4 = std::make_unique<Fsr4Upscaler>(instance, scheduler);
        if (BbSettings::IsFsr4(upscaler)) BbSettings::Get().fsr4_problem = nullptr;
    }
    const int dlss_rr_preset = BbSettings::EffectiveDlssRrPreset();
    if (applied_upscaler != upscaler || applied_dlss_preset != dlss_preset ||
        applied_dlss_rr_preset != dlss_rr_preset) {
        fsr4_failed = false; // retry after a menu change
        dlss_failed = false;
        dlss_rr_failed = false;
    }
    applied_dlss_rr_preset = dlss_rr_preset;
    rr_guides_ready = false;
    rr_guides_has_hit_dist = false;
    if (!WantsDlssRr()) {
        BbStats::dlss_rr_active.store(false, std::memory_order_relaxed);
        if (rr_diff_albedo_image || dlss_rr_feature_live) {
            ReleaseDlssRrGuideResources(/*wait_idle=*/true);
        }
    }
    // Dynamic scene resolution scaling (live preset switching) works on all GPUs.
    // On GPUs without D32S8 blit support, UI depth is cleared instead of copied from scene.
    if (!scaled_session) {
        scene_targets.SetSize(SceneResolution::ForPreset(active ? preset : 0,
                                                        {target_width, target_height}));
        render_width = scene_targets.Size().width;
        render_height = scene_targets.Size().height;
        BbSettings::Get().active_render_width = render_width;
        BbSettings::Get().active_render_height = render_height;
    } else {
        const auto base = scene_targets.BaseSize();
        // Live preset scaling uses reduced SceneTargets proxies (which also support D32S8 on
        // AMD RADV via VK_EXT_shader_stencil_export even when D32S8 lacks vkCmdBlitImage support).
        const bool can_live_scale = depth_blit || instance.IsShaderStencilExportSupported();
        auto active_size = can_live_scale
            ? SceneResolution::ForPreset(active ? preset : 0, {target_width, target_height})
            : base;
        if (active_size.width > base.width || active_size.height > base.height) {
            // Preserve the target aspect ratio and keep render <= output (never snap to a wider
            // startup base like 5120x1440 when switching live to 4:3 2048x1536, which breaks
            // aspect ratio and feeds illegal internal_width > backbuffer_width into DLSS-G).
            active_size = SceneResolution::FitInside(active_size, base);
        }
        scene_targets.SetSize(active_size);
        BbSettings::Get().active_render_width = active_size.width;
        BbSettings::Get().active_render_height = active_size.height;
    }
    if (changed || !dispatched_last_frame) reset = true;
    if (changed) jitter_index = 0;
    applied_preset = preset;
    applied_output = output;
    applied_upscaler = upscaler;
    applied_dlss_preset = dlss_preset;
    applied_aa_mode = aa_mode;
    last_active = active;
    last_jitter = jitter_on;
    dispatched_last_frame = false;

    // Diagnostics BB_UI_TRACE=1: the draws of frames that ended without the output-size UI
    // (their display buffer is shown as the game drew it, at its own size), and of one that had it.
    if (ui_trace_on) {
        static int bad = 0, good = 0;
        if ((!ui_phase && Scaled() && good > 0 && bad < 12) || (ui_phase && good < 1)) {
            ++(ui_phase ? good : bad);
            std::printf("UI trace: frame %llu %s:%s\n",
                        (unsigned long long)BbStats::frame_number.load(std::memory_order_relaxed),
                        ui_phase ? "with the output-size UI" : "WITHOUT it", ui_trace.c_str());
        }
        ui_trace.clear();
    }
    // The display pass of an upscaled frame reads the upscaled UI image (or the guest's
    // already-output-sized ui_color directly when UI ran in-place).
    display_redirect = ui_phase;
    display_in_place = ui_phase && ui_in_place;
    mt_redirected_sampled_id.store(
        (display_redirect && !display_in_place) ? ui_color.index : 0u,
        std::memory_order_relaxed);
    mt_ui_color_id.store(0u, std::memory_order_relaxed);
    if (display_in_place) {
        if (ui_in_place_streak < 120u) {
            ++ui_in_place_streak;
        }
    } else if (ui_phase) {
        ui_in_place_streak = 0u;
    }
    ui_phase = false;
    ui_in_place = false;
    ui_hud_started = false;
    ui_read_barrier = false;
    has_last_sampled_view = false;
    const bool fg_wanted_now = frame_generation && frame_generation->Wanted();
    if (!active && (context || resources_ready || motion_image || output_image || opaque_image ||
                    reactive_image || fsr4_linear_image || taa_history[0] || live_color_image ||
                    live_depth_image)) {
        // Reclaim ~70-95 MiB of FSR 3 / DLSS / TAA context & intermediate VRAM immediately when
        // upscaling is switched Off instead of holding it for the rest of the session.
        ReleaseUpscalerResources();
    }
    {
        const auto& sharpen_s = BbSettings::Get();
        const float sharp_val = sharpen_s.sharpness.load(std::memory_order_relaxed);
        const bool sharp_on = sharpen_s.sharpen.load(std::memory_order_relaxed) && sharp_val > 0.0f;
        const bool need_extra_copy = sharp_on && (!active || UseDlss() || sharp_val > 1.0f);
        const bool need_extra_ldr_scratch =
            sharp_on &&
            (!active || (!UseDlss() && !UseFsr4() && !WantsPrePostHdr() && sharp_val > 1.0f));
        if (!need_extra_copy && (extra_sharpen_image || extra_sharpen_ldr_image)) {
            scheduler.DeferOperation([img = std::move(extra_sharpen_image),
                                      view = std::move(extra_sharpen_view),
                                      ldr_img = std::move(extra_sharpen_ldr_image),
                                      ldr_view = std::move(extra_sharpen_ldr_view)]() mutable {
                view.reset();
                img.Destroy();
                ldr_view.reset();
                ldr_img.Destroy();
            });
            extra_sharpen_width = extra_sharpen_height = 0;
            extra_sharpen_ldr_width = extra_sharpen_ldr_height = 0;
        } else if (!need_extra_ldr_scratch && extra_sharpen_ldr_image) {
            scheduler.DeferOperation([ldr_img = std::move(extra_sharpen_ldr_image),
                                      ldr_view = std::move(extra_sharpen_ldr_view)]() mutable {
                ldr_view.reset();
                ldr_img.Destroy();
            });
            extra_sharpen_ldr_width = extra_sharpen_ldr_height = 0;
        }
    }
    if (!fg_wanted_now && fg_motion_image) {
        scheduler.Finish();
        fg_motion_view.reset();
        fg_motion_image = VideoCore::HostImage{};
        fg_motion_w = fg_motion_h = 0;
    }
    if (UiComposition::ShouldReleaseLowVramUi(active, fg_wanted_now, display_redirect,
                                              ui_in_place_streak,
                                              bool(ui_image) || bool(ui_depth_image),
                                              instance.IsLowVramDevice())) {
        // Reclaim Title-Screen off-screen UI targets (~16-20 MiB on 16:10/non-16:9 displays) once
        // gameplay has settled into zero-copy in-place UI composition on <= 4.5 GiB GPUs.
        ReleaseUiResources();
    }
    if (frame_generation) {
        if (!fg_wanted_now) {
            frame_generation->ReleaseResources();
        } else {
            const u32 out_w = Scaled() ? target_width : 1920u;
            const u32 out_h = Scaled() ? target_height : 1080u;
            const u32 active_rw = u32(BbSettings::Get().active_render_width.load());
            const u32 active_rh = u32(BbSettings::Get().active_render_height.load());
            const u32 rw = active_rw > 0 ? active_rw : out_w;
            const u32 rh = active_rh > 0 ? active_rh : out_h;
            const bool hdr_out = BbSettings::Get().hdr_output.load(std::memory_order_relaxed);
            const vk::Format warm_fmt =
                (ui_format != vk::Format::eUndefined)
                    ? ui_format
                    : (hdr_out ? vk::Format::eA2B10G10R10UnormPack32 : vk::Format::eR8G8B8A8Unorm);
            const bool warm_hdr =
                (warm_fmt == vk::Format::eR16G16B16A16Sfloat) ||
                (hdr_out && warm_fmt == vk::Format::eA2B10G10R10UnormPack32);
            frame_generation->WarmUp(rw, rh, out_w, out_h, warm_fmt, warm_hdr);
        }
    }
    done_this_frame = false;
    hdr_prepost_done = false;
    smaa_done = false;
    ldr_target = {};
    scene_color = {};
    snapshot_taken = false;
    opaque_valid = false;
    mask_ready = false;
    const float live_mip_bias = SceneMipBias();
    mt_scene_mip_bias_bits.store(std::bit_cast<u32>(live_mip_bias), std::memory_order_relaxed);
    {
        static float reported_mt = 0.0f;
        if (live_mip_bias != reported_mt) {
            reported_mt = live_mip_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", live_mip_bias);
        }
    }
    // Halton(2, 3); the menu or toggle 1 << 25 disables it.
    flip_frame_started = true;
    const u32 next_eff_flips = stage_b_flips_retired + 1u;
    if (!jitter_on) {
        jitter = {};
        mt_jitter_state.store(PackMtJitterState(next_eff_flips, jitter_index, 8u, false),
                              std::memory_order_release);
        return changed;
    }
    if (smaa_t2x_active) {
        // SMAA T2x 2-phase diagonal RGSS subpixel jitter (Jimenez et al. SIGGRAPH 2012):
        // phase 1 -> (-0.25, -0.25) -> subsampleIndices (1,1,1,0); phase 2 -> (+0.25, +0.25) -> (2,2,2,0).
        jitter_index = (jitter_index % 2u) + 1u;
        jitter = (jitter_index == 1u) ? std::array<float, 2>{-0.25f, -0.25f}
                                      : std::array<float, 2>{+0.25f, +0.25f};
        mt_jitter_state.store(PackMtJitterState(next_eff_flips, jitter_index, 2u, true),
                              std::memory_order_release);
        return changed;
    }
    // CameraMotion::OnDisplayPass has already cleared Depth(). Use the context's render
    // size, which survives the frame boundary (Performance 960 -> 1920 needs 32 phases).
    const u32 active_w = u32(BbSettings::Get().active_render_width.load());
    u32 phases = Scaled() ? Motion::JitterPhases(active_w ? active_w : render_width, target_width)
        : Motion::JitterPhases(scene_targets.Size().width, 1920);
    if (WantsDlssRr() && phases < 32u) {
        phases = 32u; // NVIDIA DLSS-RR Integration Guide §3.6: >= 32 Halton jitter phases
    }
    jitter_index = jitter_index % phases + 1;
    jitter = {Halton(jitter_index, 2) - 0.5f, Halton(jitter_index, 3) - 0.5f};
    mt_jitter_state.store(PackMtJitterState(next_eff_flips, jitter_index, phases, true),
                          std::memory_order_release);
    return changed;
}

void TemporalUpscaler::OnDispatch(u64 cs_hash) {
    if (cs_hash != trigger_hash || done_this_frame || failed || Scaled()) {
        return;
    }
    done_this_frame = true;
    if (!scene_color || !camera_motion.Ready() || !Active()) {
        reset = true;
        return;
    }
    Run();
}

bool TemporalUpscaler::WantsPrePostHdr() const noexcept {
    static const bool env_on = [] {
        const char* env = std::getenv("BB_HDR_PREPOST_AA");
        return !(env && env[0] == '0');
    }();
    // Wait for OnFrameStart() to synchronize applied_upscaler/applied_preset and resize
    // scene_targets on a clean frame boundary before creating a new upscaler context.
    return env_on && Active() && !failed && !done_this_frame &&
           applied_upscaler == BbSettings::EffectiveUpscaler() &&
           applied_preset == BbSettings::RenderPreset() && camera_motion.Ready() &&
           bool(camera_motion.Depth());
}

TemporalUpscaler::PrePostInput TemporalUpscaler::ResolvePrePostInput(
    VideoCore::ImageId hdr_id, vk::ImageView default_hdr_view, VideoCore::ImageId depth_id,
    vk::ImageView default_depth_view) {
    PrePostInput res{};
    auto& hdr_img = texture_cache.GetImage(hdr_id);
    const u32 iw = hdr_img.info.size.width;
    const u32 ih = hdr_img.info.size.height;
    const u32 ow = Scaled() ? target_width : iw;
    const u32 oh = Scaled() ? target_height : ih;
    res.output_extent = vk::Extent2D{ow, oh};

    const VideoCore::ImageId cam_depth_id = camera_motion.Depth();
    const VideoCore::ImageId eff_depth_id = depth_id ? depth_id : cam_depth_id;
    const bool depth_eligible =
        !eff_depth_id || scene_targets.EligibleScene(texture_cache.GetImage(eff_depth_id));

    if (scene_targets.Reduced() && scene_targets.EligibleScene(hdr_img) && depth_eligible) {
        VideoCore::ImageViewInfo ci{};
        ci.format = hdr_img.info.pixel_format;
        const auto cp = scene_targets.Read(
            hdr_id, ci,
            vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eFragmentShader,
            vk::AccessFlagBits2::eShaderRead);
        res.color_image = cp.image;
        res.color_view = cp.view;
        res.color_layout = cp.layout;
        res.color_usage = cp.usage;
        res.render_extent = vk::Extent2D{scene_targets.Size().width, scene_targets.Size().height};
        res.reduced_proxy = true;

        if (eff_depth_id) {
            auto& d_img = texture_cache.GetImage(eff_depth_id);
            VideoCore::ImageViewInfo di{};
            di.format = d_img.info.pixel_format;
            const auto dp = scene_targets.Read(
                eff_depth_id, di,
                vk::PipelineStageFlagBits2::eComputeShader |
                    vk::PipelineStageFlagBits2::eFragmentShader,
                vk::AccessFlagBits2::eShaderRead);
            res.depth_image = dp.image;
            res.depth_view = dp.view;
            res.depth_layout = dp.layout;
            res.depth_format = d_img.info.pixel_format;
        }
        return res;
    }

    const auto [guest_w, guest_h] = Scaled() ? SceneSize(iw, ih) : std::array<u32, 2>{iw, ih};
    res.color_image = hdr_img.GetImage();
    res.color_view = default_hdr_view;
    res.color_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    res.color_usage = hdr_img.usage_flags;
    res.render_extent = vk::Extent2D{guest_w, guest_h};
    if (eff_depth_id) {
        auto& d_img = texture_cache.GetImage(eff_depth_id);
        res.depth_image = d_img.GetImage();
        res.depth_view = default_depth_view;
        res.depth_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        res.depth_format = d_img.info.pixel_format;
    }
    return res;
}

TemporalUpscaler::PrePostHdrResult TemporalUpscaler::RunPrePostHdr(
    VideoCore::ImageId hdr_id, vk::Image src_img, vk::ImageView src_view,
    vk::ImageLayout src_layout, vk::Extent2D src_extent, vk::ImageUsageFlags src_usage,
    bool src_is_guest_hdr, VideoCore::ImageId out_id, vk::Format out_format,
    vk::Extent2D out_extent_guest) {
    PrePostHdrResult result{};
    if (!WantsPrePostHdr() || !hdr_id || !src_img || !src_view || !camera_motion.Depth()) {
        return result;
    }
    auto& hdr_guest = texture_cache.GetImage(hdr_id);
    auto& depth = texture_cache.GetImage(camera_motion.Depth());
    if (hdr_guest.info.pixel_format != vk::Format::eR16G16B16A16Sfloat) {
        return result;
    }
    const u32 ow = Scaled() ? target_width : hdr_guest.info.size.width;
    const u32 oh = Scaled() ? target_height : hdr_guest.info.size.height;
    u32 w = src_extent.width;
    u32 h = src_extent.height;
    const bool reduced_proxy = scene_targets.Reduced() &&
                               scene_targets.EligibleScene(hdr_guest) &&
                               scene_targets.EligibleScene(depth);
    if (!reduced_proxy && scaled_session && depth_blit) {
        const auto req = SceneResolution::ForPreset(applied_preset, {ow, oh});
        if (req.width > 0 && req.height > 0 && req.width <= src_extent.width &&
            req.height <= src_extent.height) {
            w = req.width;
            h = req.height;
        }
    }
    if (w == 0 || h == 0 || ow == 0 || oh == 0 || w > ow || h > oh) {
        return result;
    }
    if (!EnsureResources(w, h, ow, oh, /*hdr=*/true)) {
        failed = true;
        return result;
    }

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
    if (auto* profiler = GpuProfiler::Get()) {
        const auto eff = BbSettings::EffectiveUpscaler();
        const bool rr_lbl = (eff == BbSettings::UpscalerDlss) && WantsDlssRr() && rr_guides_ready;
        const char* label =
            rr_lbl                              ? "upscaler RunPrePostHdr (DLSS-RR) [Linear HDR]"
            : eff == BbSettings::UpscalerDlss   ? "upscaler RunPrePostHdr (DLSS/DLAA) [Linear HDR]"
            : eff == BbSettings::UpscalerFsr411 ? "upscaler RunPrePostHdr (FSR 4.1.1) [Linear HDR]"
            : eff == BbSettings::UpscalerFsr4   ? "upscaler RunPrePostHdr (FSR 4) [Linear HDR]"
            : eff == BbSettings::UpscalerTaa    ? "upscaler RunPrePostHdr (TAA) [Linear HDR]"
                                                : "upscaler RunPrePostHdr (FSR 3.1) [Linear HDR]";
        profiler->Mark(0xF5A2'0000ull ^ std::hash<std::string_view>{}(label),
                       [label] { return std::string{label}; });
    }

    scheduler.EndRendering();
    const auto depth_format = depth.info.pixel_format;
    vk::Image input_color = src_img;
    vk::ImageView input_color_view = src_view;
    vk::ImageUsageFlags input_color_usage = src_usage;
    vk::Image input_depth = depth.GetImage();
    vk::ImageView input_depth_view{};
    vk::ImageLayout input_depth_layout = vk::ImageLayout::eGeneral;
    vk::ImageUsageFlags input_depth_usage = depth.usage_flags;
    u32 source_width = src_extent.width;
    u32 source_height = src_extent.height;

    const auto record_barrier = [&](vk::Image image, vk::ImageAspectFlags aspect,
                                    vk::ImageLayout old_layout, vk::PipelineStageFlags2 src_stage,
                                    vk::AccessFlags2 src_access, vk::ImageLayout new_layout,
                                    vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = old_layout,
            .newLayout = new_layout,
            .image = image,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
        scheduler.Record([b](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
        });
    };

    if (reduced_proxy) {
        VideoCore::ImageViewInfo di{};
        di.format = depth_format;
        const auto dp = scene_targets.Read(camera_motion.Depth(), di);
        input_depth = dp.image;
        input_depth_view = dp.view;
        input_depth_layout = dp.layout;
        input_depth_usage = dp.usage;
        if (src_is_guest_hdr) {
            VideoCore::ImageViewInfo ci{};
            ci.format = hdr_guest.info.pixel_format;
            const auto cp = scene_targets.Read(hdr_id, ci);
            input_color = cp.image;
            input_color_view = cp.view;
            input_color_usage = cp.usage;
        } else if (src_layout != vk::ImageLayout::eGeneral) {
            record_barrier(input_color, vk::ImageAspectFlagBits::eColor, src_layout,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead,
                           vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                           vk::AccessFlagBits2::eShaderRead);
        }
        source_width = w;
        source_height = h;
    } else if (w != src_extent.width || h != src_extent.height) {
        EnsureLiveInputResources(w, h, vk::Format::eR16G16B16A16Sfloat, depth_format);
        runtime.Transit(&depth, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        if (src_is_guest_hdr) {
            runtime.Transit(&hdr_guest, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
        }
        runtime.FlushBarriers();
        if (!src_is_guest_hdr) {
            record_barrier(src_img, vk::ImageAspectFlagBits::eColor, src_layout,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead,
                           vk::ImageLayout::eTransferSrcOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferRead);
        }
        const vk::Image src_c = src_img;
        const vk::Image src_d = depth.GetImage();
        const vk::Image dst_c = vk::Image(live_color_image);
        const vk::Image dst_d = vk::Image(live_depth_image);
        const auto d_aspect =
            vk::ImageAspectFlagBits::eDepth |
            (depth_format == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eStencil
                                                          : vk::ImageAspectFlags{});
        const vk::ImageBlit blit_c{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                     vk::Offset3D{s32(src_extent.width), s32(src_extent.height), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        const vk::ImageBlit blit_d{
            .srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                     vk::Offset3D{s32(src_extent.width), s32(src_extent.height), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        scheduler.Record([src_c, src_d, dst_c, dst_d, d_aspect, blit_c, blit_d](vk::CommandBuffer cmd) {
            const std::array<vk::ImageMemoryBarrier2, 2> pre{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                 .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = dst_c,
                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
                {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                 .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .oldLayout = vk::ImageLayout::eUndefined,
                 .newLayout = vk::ImageLayout::eTransferDstOptimal,
                 .image = dst_d,
                 .subresourceRange = {d_aspect, 0, 1, 0, 1}},
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = pre.data()});
            cmd.blitImage(src_c, vk::ImageLayout::eTransferSrcOptimal, dst_c,
                          vk::ImageLayout::eTransferDstOptimal, blit_c, vk::Filter::eLinear);
            cmd.blitImage(src_d, vk::ImageLayout::eTransferSrcOptimal, dst_d,
                          vk::ImageLayout::eTransferDstOptimal, blit_d, vk::Filter::eNearest);
            const std::array<vk::ImageMemoryBarrier2, 2> post{{
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = dst_c,
                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
                {.srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                 .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                 .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                 .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                 .newLayout = vk::ImageLayout::eGeneral,
                 .image = dst_d,
                 .subresourceRange = {d_aspect, 0, 1, 0, 1}},
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = post.data()});
        });
        input_color = dst_c;
        input_color_view = *live_color_view;
        input_color_usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                            vk::ImageUsageFlagBits::eTransferDst |
                            vk::ImageUsageFlagBits::eTransferSrc;
        input_depth = dst_d;
        input_depth_view = *live_depth_view;
        input_depth_usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst |
                            vk::ImageUsageFlagBits::eTransferSrc |
                            vk::ImageUsageFlagBits::eDepthStencilAttachment;
        source_width = w;
        source_height = h;
    } else {
        input_depth_view = CachedView(depth, depth_format, vk::ImageAspectFlagBits::eDepth);
        runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        if (src_is_guest_hdr) {
            input_color_view = CachedView(hdr_guest, vk::Format::eR16G16B16A16Sfloat,
                                          vk::ImageAspectFlagBits::eColor);
            runtime.Transit(&hdr_guest, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
            source_width = hdr_guest.info.size.width;
            source_height = hdr_guest.info.size.height;
        }
        runtime.FlushBarriers();
        if (!src_is_guest_hdr && src_layout != vk::ImageLayout::eGeneral) {
            record_barrier(input_color, vk::ImageAspectFlagBits::eColor, src_layout,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderRead,
                           vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                           vk::AccessFlagBits2::eShaderRead);
        }
    }

    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
    const auto rw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    record_barrier(vk::Image(motion_image), vk::ImageAspectFlagBits::eColor,
                   vk::ImageLayout::eUndefined, compute, vk::AccessFlagBits2::eNone,
                   vk::ImageLayout::eGeneral, compute, vk::AccessFlagBits2::eShaderWrite);
    record_barrier(vk::Image(output_image), vk::ImageAspectFlagBits::eColor,
                   vk::ImageLayout::eUndefined, compute, vk::AccessFlagBits2::eNone,
                   vk::ImageLayout::eGeneral, compute, rw);

    camera_motion.RecordMotion(input_depth_view, *motion_view, w, h);
    record_barrier(vk::Image(motion_image), vk::ImageAspectFlagBits::eColor,
                   vk::ImageLayout::eGeneral, compute, vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral,
                   (UseDlss() || UseFsr4()) ? all : compute,
                   vk::AccessFlagBits2::eShaderRead);

    const bool has_reactive = ReactiveOn() && (mask_ready || RecordReactive(input_color_view));

    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - last_frame).count();
    if (frame_ms <= 0.0f || frame_ms > 200.0f) {
        frame_ms = 16.6f;
    }
    last_frame = now;
    const bool frame_reset = reset;

    bool dispatched = false;
    const int eff_up = BbSettings::EffectiveUpscaler();
    if (eff_up == BbSettings::UpscalerTaa || UseFsr4() || UseDlss()) {
        const auto cmdbuf = scheduler.CommandBuffer();
        if (eff_up == BbSettings::UpscalerTaa) {
            RecordTaa(cmdbuf, input_color_view, input_depth_view, has_reactive);
            dispatched = true;
        } else if (UseDlss()) {
            fsr4_linear_frame = false;
            dispatched = RecordDlss(
                cmdbuf,
                {input_color, input_color_view, vk::Format::eR16G16B16A16Sfloat,
                 vk::ImageAspectFlagBits::eColor, source_width, source_height},
                {input_depth, input_depth_view, depth_format, vk::ImageAspectFlagBits::eDepth,
                 source_width, source_height},
                w, h, ow, oh, frame_ms, /*hdr=*/true);
        } else {
            // Native Linear HDR into FSR 4 / 4.1.1: skips both sRGB decode and re-encode passes!
            fsr4_linear_frame = false;
            dispatched = RecordFsr4(cmdbuf,
                                    {input_color, input_color_view, source_width, source_height},
                                    {input_depth, input_depth_view, source_width, source_height,
                                     depth_format},
                                    w, h, ow, oh, frame_ms);
            if (dispatched && has_reactive) {
                RecordFsr4Reactive(cmdbuf, input_color_view, w, h, ow, oh);
            }
        }
        if (dispatched && eff_up != BbSettings::UpscalerTaa) {
            ExtraSharpen(vk::Image(output_image), false, ow, oh);
        }
    } else {
        const auto& settings = BbSettings::Get();
        FfxVkPortableUpscaleDispatchInfo info{};
        info.structSize = sizeof(info);
        info.color = Describe(input_color, vk::Format::eR16G16B16A16Sfloat, source_width,
                              source_height, input_color_usage, vk::ImageAspectFlagBits::eColor,
                              FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        info.depth = Describe(input_depth, depth_format, source_width, source_height,
                              input_depth_usage, vk::ImageAspectFlagBits::eDepth,
                              FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        info.motionVectors = Describe(
            vk::Image(motion_image), vk::Format::eR16G16Sfloat, w, h,
            vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
            vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        info.output = Describe(
            vk::Image(output_image), vk::Format::eR16G16B16A16Sfloat, ow, oh,
            vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
        info.exposure.structSize = sizeof(info.exposure);
        info.reactiveMask.structSize = sizeof(info.reactiveMask);
        if (has_reactive) {
            info.reactiveMask = Describe(
                vk::Image(reactive_image), vk::Format::eR8Unorm, w, h,
                vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        }
        info.transparencyAndCompositionMask.structSize =
            sizeof(info.transparencyAndCompositionMask);
        const float sign = BbToggle::Disabled(1u << 26) ? -1.0f : 1.0f;
        info.jitterOffset = {sign * jitter[0], sign * jitter[1]};
        info.motionVectorScale = {1.0f, 1.0f};
        info.renderSize = {w, h};
        info.outputSize = {ow, oh};
        info.frameTimeMilliseconds = frame_ms;
        info.preExposure = 1.0f;
        info.cameraNear = camera_motion.Near();
        info.cameraFar = 3000.0f;
        info.cameraVerticalFovRadians = camera_motion.VerticalFov();
        info.viewSpaceToMeters = 1.0f;
        info.sharpness = std::min(settings.sharpness.load(), 1.0f);
        info.enableSharpening = settings.sharpen ? VK_TRUE : VK_FALSE;
        info.reset = reset ? VK_TRUE : VK_FALSE;
        info.frameId = frame_id++;

        FfxVkPortableUpscaleCreateInfo create_info{};
        create_info.structSize = sizeof(create_info);
        create_info.flags =
            FFX_VK_PORTABLE_CONTEXT_HDR_COLOR_INPUT | FFX_VK_PORTABLE_CONTEXT_AUTO_EXPOSURE;
        create_info.maxRenderSize = {w, h};
        create_info.maxOutputSize = {ow, oh};
        auto checked = info;
        checked.commandBuffer = reinterpret_cast<VkCommandBuffer>(uintptr_t{1});
        if (const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&create_info, &checked)) {
            PrintIssues("prepost hdr dispatch", issues);
            failed = true;
        } else {
            scheduler.Record([this, ctx = context, info](vk::CommandBuffer cmdbuf) mutable {
                info.commandBuffer = cmdbuf;
                if (ffxVkPortableUpscaleContextRecordDispatch(ctx, &info) != FFX_VK_PORTABLE_OK) {
                    std::printf("Upscaler: FSR 3 Linear HDR dispatch failed\n");
                    dispatch_failed.store(true, std::memory_order_relaxed);
                }
            });
            dispatched = true;
            ExtraSharpen(vk::Image(output_image), false, ow, oh);
        }
    }

    if (!dispatched) {
        // Prevent the downstream LDR post-tonemap hook from retrying on the same frame and
        // thrashing EnsureResources(hdr=true <-> hdr=false) with scheduler.Finish() stalls (#52).
        done_this_frame = true;
        return result;
    }

    reset = false;
    dispatched_last_frame = true;
    done_this_frame = true;
    hdr_prepost_done = true;

    // Debug overlay (Show mask / Show motion vectors) in-place on Linear HDR output before NativePostFX.
    RecordDebugOverlay(vk::Image(output_image), false, ow, oh, has_reactive);

    // Transition reconstructed Linear HDR output for downstream NativePostFX compute/fragment reads.
    record_barrier(vk::Image(output_image), vk::ImageAspectFlagBits::eColor,
                   vk::ImageLayout::eGeneral, all, rw, vk::ImageLayout::eShaderReadOnlyOptimal,
                   vk::PipelineStageFlagBits2::eComputeShader |
                       vk::PipelineStageFlagBits2::eFragmentShader,
                   vk::AccessFlagBits2::eShaderRead);

    // If output_extent != guest out_image (upscaling) or FrameGen needs ui_image, let NativePostFX
    // Tonemap render directly into ui_image at full output resolution (zero extra blit!).
    // Works at every output resolution (including 1920x1080 Native AA when Frame Generation is on).
    const bool fg_wanted = frame_generation && frame_generation->Wanted();
    const bool need_ui_target =
        (Scaled() && (w != ow || h != oh || reduced_proxy ||
                      out_extent_guest.width != ow || out_extent_guest.height != oh)) ||
        fg_wanted;
    if (need_ui_target) {
        EnsureUiResources(ow, oh, out_format, depth_format);
        PrepareUiDepth(camera_motion.Depth());
        record_barrier(vk::Image(ui_image), vk::ImageAspectFlagBits::eColor,
                       vk::ImageLayout::eUndefined, all,
                       vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                       vk::ImageLayout::eColorAttachmentOptimal,
                       vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                       vk::AccessFlagBits2::eColorAttachmentWrite);
        CaptureFrameGenScene(input_depth, depth_format, input_depth_layout, vk::Image(motion_image),
                             *motion_view, w, h, ow, oh, frame_ms, frame_reset);
        ui_phase = true;
        ui_in_place = false;
        ui_hud_started = false;
        hudless_taken = false;
        ui_color = out_id;
        ui_depth = camera_motion.Depth();
        mt_ui_color_id.store(out_id.index, std::memory_order_relaxed);
        mt_redirected_sampled_id.store(out_id.index, std::memory_order_relaxed);
        result.use_ui_target = true;
        result.ui_image = vk::Image(ui_image);
        result.ui_view = Mirror(vk::Image(ui_image), ui_views, out_format, {});
    }

    scheduler.BumpDescriptorStateEpoch();
    result.executed = true;
    result.image = vk::Image(output_image);
    result.view = *output_view;
    result.extent = vk::Extent2D{ow, oh};
    return result;
}

void TemporalUpscaler::ReleaseUpscalerResources() {
    bool has_taa_history = false;
    for (u32 i = 0; i < taa_history.size(); ++i) {
        if (bool(taa_history[i]) || bool(taa_history_views[i])) {
            has_taa_history = true;
            break;
        }
    }
    // Skip draining the GPU when creating upscaler resources for the very first time so the
    // first world frame does not stall behind queued loading uploads.
    const bool had_resources =
        resources_ready || context != nullptr || bool(motion_view) || bool(output_view) ||
        bool(opaque_view) || bool(reactive_view) || bool(fsr4_linear_view) ||
        bool(motion_image) || bool(output_image) || bool(opaque_image) ||
        bool(reactive_image) || bool(fsr4_linear_image) || has_taa_history ||
        bool(live_color_view) || bool(live_depth_view) || bool(live_color_image) ||
        bool(live_depth_image);
    if (had_resources) {
        scheduler.Finish();
    }
    if (!WantsDlssRr()) {
        ReleaseDlssRrGuideResources(/*finish_gpu=*/!had_resources);
    }
    resources_ready = false;
    resources_fsr4 = false;
    resources_taa = false;
    if (context) {
        ffxVkPortableUpscaleContextDestroy(context);
        context = nullptr;
    }
    motion_view.reset();
    output_view.reset();
    opaque_view.reset();
    reactive_view.reset();
    fsr4_linear_view.reset();
    motion_image = VideoCore::HostImage{};
    output_image = VideoCore::HostImage{};
    opaque_image = VideoCore::HostImage{};
    reactive_image = VideoCore::HostImage{};
    fsr4_linear_image = VideoCore::HostImage{};
    for (u32 i = 0; i < taa_history.size(); ++i) {
        taa_history_views[i].reset();
        taa_history[i] = VideoCore::HostImage{};
    }
    live_color_view.reset();
    live_depth_view.reset();
    live_color_image = VideoCore::HostImage{};
    live_depth_image = VideoCore::HostImage{};
    live_input_w = live_input_h = 0;
    live_color_fmt = live_depth_fmt = vk::Format::eUndefined;
    width = height = out_width = out_height = 0;
    opaque_valid = false;
    opaque_layout_general = false;
    reset = true;
}

void TemporalUpscaler::ReleaseUiResources() {
    const bool had_ui = !ui_views.empty() || bool(ui_view) || bool(ui_storage_view) ||
                        bool(ui_depth_view) || bool(ui_image) || bool(ui_depth_image);
    if (had_ui) {
        if (frame_generation) {
            frame_generation->ResetHistory();
        }
        scheduler.Finish();
        ++ui_generation;
    }
    ui_views.clear();
    ui_view.reset();
    ui_storage_view.reset();
    ui_depth_view.reset();
    ui_image = VideoCore::HostImage{};
    ui_depth_image = VideoCore::HostImage{};
    ui_width = ui_height = 0;
    ui_format = vk::Format::eUndefined;
    ui_depth_format = vk::Format::eUndefined;
    {
        std::scoped_lock lock{display_mutex};
        displays.clear();
    }
}

bool TemporalUpscaler::EnsureResources(u32 w, u32 h, u32 ow, u32 oh, bool hdr) {
    // DLSS, like FSR 4, has its own context: no portable FSR 3 context is made.
    const bool use_fsr4 = UseFsr4() || UseDlss();
    const bool use_taa = BbSettings::EffectiveUpscaler() == BbSettings::UpscalerTaa;
    if (use_taa && (w > ow || h > oh)) {
        taa_size_fallback = true;
        if (!taa_fallback_logged) {
            taa_fallback_logged = true;
            std::printf("TAA: render %ux%u exceeds output %ux%u — falling back to SMAA T2x\n",
                        w, h, ow, oh);
        }
        return false;
    }
    if (resources_ready && w == width && h == height && ow == out_width && oh == out_height &&
        hdr == context_hdr && use_fsr4 == resources_fsr4 && use_taa == resources_taa) {
        return true;
    }
    // FSR 4 and DLSS share identical motion/output/opaque/reactive resources across HDR and LDR
    // paths (only the optional sRGB->linear scratch image is needed for LDR FSR 4). Switching
    // between PrePost HDR and LDR (e.g. during loading screens / fast travel transitions) must
    // not drain the GPU via scheduler.Finish() or churn VkImageView handles (#52).
    if (resources_ready && use_fsr4 && resources_fsr4 && !use_taa && !resources_taa &&
        w == width && h == height && ow == out_width && oh == out_height) {
        context_hdr = hdr;
        if (!hdr && UseFsr4() && !fsr4_linear_image) {
            const auto device = instance.GetDevice();
            const auto allocator = instance.GetAllocator();
            fsr4_linear_image = VideoCore::HostImage(device, allocator);
            fsr4_linear_image.Create(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = vk::Format::eR16G16B16A16Sfloat,
                .extent = {w, h, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .tiling = vk::ImageTiling::eOptimal,
                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            fsr4_linear_view = Check(device.createImageViewUnique({
                .image = vk::Image(fsr4_linear_image),
                .viewType = vk::ImageViewType::e2D,
                .format = vk::Format::eR16G16B16A16Sfloat,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            }));
        }
        reset = true;
        return true;
    }
    const auto device = instance.GetDevice();
    // Destroy the previous FSR 3 context AND all shared upscaler images (motion/output/opaque/
    // reactive, ~35+ MiB) BEFORE creating the new context so 2 GB GPUs do not OOM on preset switch.
    ReleaseUpscalerResources();
    width = w;
    height = h;
    out_width = ow;
    out_height = oh;
    context_hdr = hdr;

    FfxVkPortableDeviceInfo device_info{};
    device_info.structSize = sizeof(device_info);
    device_info.instance = instance.GetInstance();
    device_info.physicalDevice = instance.GetPhysicalDevice();
    device_info.device = device;
    device_info.getDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    device_info.queue = instance.GetGraphicsQueue();
    device_info.queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex();
    // BB_FSR3_FP32=1 / BB_FSR3_WAVE32=1: FSR 3.1 without its FP16 / wave64 shader variants.
    // On a ROG Ally (gfx1103, SteamOS Mesa) about 15 % of its output was NaN or ±65504 while
    // FSR 4 from the same inputs was fine (#85): these pick the variants to compare.
    const auto env_on = [](const char* name) {
        const char* value = std::getenv(name);
        return value && value[0] == '1';
    };
    device_info.shaderFloat16Enabled =
        instance.IsShaderFloat16Enabled() && !env_on("BB_FSR3_FP32");
    device_info.subgroupSizeControlEnabled =
        instance.IsSubgroupSizeControlEnabled() && !env_on("BB_FSR3_WAVE32");
    device_info.synchronization2Enabled = VK_TRUE;
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;

    FfxVkPortableUpscaleCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    // Native AA runs on the HDR scene color; scaled presets on the game's tonemapped frame.
    create_info.flags = hdr ? FFX_VK_PORTABLE_CONTEXT_HDR_COLOR_INPUT |
                                  FFX_VK_PORTABLE_CONTEXT_AUTO_EXPOSURE
                            : 0;
    create_info.maxRenderSize = {w, h};
    create_info.maxOutputSize = {ow, oh};
    // FSR 4 has its own model context (vk_fsr4); the images below are shared.
    if (!use_fsr4 && !use_taa) {
        if (const u64 issues = ffxVkPortableValidateUpscaleCreateInfo(&create_info)) {
            PrintIssues("create info", issues);
            return false;
        }
        FfxVkPortableResult rc = ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &context);
        if (rc != FFX_VK_PORTABLE_OK &&
            (rc == FFX_VK_PORTABLE_ERROR_OUT_OF_MEMORY || rc == FFX_VK_PORTABLE_ERROR_VULKAN ||
             rc == FFX_VK_PORTABLE_ERROR_BACKEND)) {
            if (texture_cache.PurgeIdleForAllocation(96ull << 20) > 0) {
                rc = ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &context);
            }
        }
        if (rc != FFX_VK_PORTABLE_OK) {
            std::printf("Upscaler: FSR 3 context creation failed (err=%d, %ux%u -> %ux%u)\n",
                        int(rc), w, h, ow, oh);
            context = nullptr;
            return false;
        }
    }

    const auto allocator = instance.GetAllocator();
    motion_view.reset();
    output_view.reset();
    motion_image = VideoCore::HostImage(device, allocator);
    motion_image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16Sfloat,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    output_image = VideoCore::HostImage(device, allocator);
    const u32 ac_family = instance.GetAsyncComputeQueueFamilyIndex();
    const bool share_output_async = instance.GetAsyncComputeQueue() &&
                                    ac_family != Instance::NoFamily &&
                                    ac_family != instance.GetGraphicsQueueFamilyIndex();
    const std::array<u32, 2> output_families{
        instance.GetGraphicsQueueFamilyIndex(),
        share_output_async ? ac_family : instance.GetGraphicsQueueFamilyIndex(),
    };
    output_image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {ow, oh, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = share_output_async ? vk::SharingMode::eConcurrent
                                          : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = share_output_async ? 2u : 0u,
        .pQueueFamilyIndices = share_output_async ? output_families.data() : nullptr,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    output_view = Check(device.createImageViewUnique({
        .image = vk::Image(output_image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    motion_view = Check(device.createImageViewUnique({
        .image = vk::Image(motion_image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    const auto make_image = [&](VideoCore::HostImage& image, vk::UniqueImageView& view,
                                vk::Format format, vk::ImageUsageFlags usage, u32 iw = 0,
                                u32 ih = 0, vk::ImageAspectFlags aspect =
                                                vk::ImageAspectFlagBits::eColor,
                                vk::ImageCreateFlags flags = {}) {
        view.reset();
        image = VideoCore::HostImage(device, allocator);
        image.Create(vk::ImageCreateInfo{
            .flags = flags,
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {iw ? iw : w, ih ? ih : h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = vk::Image(image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        }));
    };
    make_image(opaque_image, opaque_view, vk::Format::eR16G16B16A16Sfloat,
               vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst |
                   vk::ImageUsageFlagBits::eTransferSrc);
    make_image(reactive_image, reactive_view, vk::Format::eR8Unorm,
               vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled);
    fsr4_linear_view.reset();
    fsr4_linear_image = VideoCore::HostImage{};
    if (UseFsr4() && !hdr) {
        make_image(fsr4_linear_image, fsr4_linear_view, vk::Format::eR16G16B16A16Sfloat,
                   vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled);
    }
    for (u32 i = 0; i < taa_history.size(); ++i) {
        taa_history_views[i].reset();
        taa_history[i] = VideoCore::HostImage{};
        if (use_taa) {
            make_image(taa_history[i], taa_history_views[i], vk::Format::eR32G32B32A32Sfloat,
                       vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                           vk::ImageUsageFlagBits::eTransferSrc,
                       ow, oh);
        }
    }
    taa_next = 0;
    CreatePipelines();
    opaque_valid = false;
    opaque_layout_general = false;
    reset = true;
    resources_ready = true;
    resources_fsr4 = use_fsr4;
    resources_taa = use_taa;
    if (use_taa) {
        const bool taau = (w < ow || h < oh);
        std::printf("%s: context %ux%u -> %ux%u (%s), no FSR model\n",
                    taau ? "TAAU" : "TAA", w, h, ow, oh,
                    hdr ? "HDR scene color" : "tonemapped frame");
        return true;
    }
    if (use_fsr4) {
        std::printf("Upscaler: FSR 4 inputs %ux%u -> %ux%u\n", w, h, ow, oh);
        return true;
    }
    FfxVkPortableMemoryUsage usage{};
    usage.structSize = sizeof(usage);
    ffxVkPortableUpscaleContextGetMemoryUsage(context, &usage);
    std::printf("Upscaler: FSR 3 context %ux%u -> %ux%u (%s), %.1f MB\n", w, h, ow, oh,
                hdr ? "HDR scene color" : "tonemapped frame", usage.totalUsageInBytes / 1e6);
    return true;
}

void TemporalUpscaler::CreatePipelines() {
    if (merge_pipeline) {
        return;
    }
    const auto device = instance.GetDevice();
    const auto storage_layout = [&](u32 count, vk::UniqueDescriptorSetLayout& layout,
                                    vk::UniquePipelineLayout& pipeline_layout, u32 push_size) {
        std::array<vk::DescriptorSetLayoutBinding, 3> bindings{};
        for (u32 i = 0; i < count; ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eStorageImage,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = count,
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                         .offset = 0,
                                         .size = push_size};
        pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
    };
    const auto compute = [&](const auto& code, vk::PipelineLayout layout) {
        const auto module = CompileSPV(code, device);
        auto pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = layout,
                }));
        device.destroyShaderModule(module);
        return pipeline;
    };
    {
        // Merge: three storage images, then the motion and object motion images (debug).
        std::array<vk::DescriptorSetLayoutBinding, 5> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = i < 3 ? vk::DescriptorType::eStorageImage
                                                   : vk::DescriptorType::eSampledImage,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        merge_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                         .offset = 0,
                                         .size = sizeof(u32)};
        merge_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*merge_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
    }
    merge_pipeline = compute(UPSCALE_MERGE_COMP, *merge_pipeline_layout);
    {
        // In-place debug overlay (Reactive mask / Motion vectors) for RunPrePostHdr & RunScaled.
        std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = i < 2 ? vk::DescriptorType::eStorageImage
                                                   : vk::DescriptorType::eSampledImage,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        debug_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                         .offset = 0,
                                         .size = sizeof(u32)};
        debug_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*debug_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
        debug_pipeline = compute(UPSCALE_DEBUG_COMP, *debug_pipeline_layout);
        debug_ldr_pipeline = compute(UPSCALE_DEBUG_LDR_COMP, *debug_pipeline_layout);
    }
    storage_layout(3, reactive_desc_layout, reactive_pipeline_layout, 3 * sizeof(float));
    reactive_pipeline = compute(UPSCALE_REACTIVE_COMP, *reactive_pipeline_layout);
    storage_layout(2, taa_sharpen_desc_layout, taa_sharpen_pipeline_layout, sizeof(float));
    taa_sharpen_pipeline = compute(TAA_SHARPEN_COMP, *taa_sharpen_pipeline_layout);
    taa_sharpen_ldr_pipeline = compute(TAA_SHARPEN_LDR_COMP, *taa_sharpen_pipeline_layout);
    taa_sharpen_ldr_in_pipeline = compute(TAA_SHARPEN_LDR_IN_COMP, *taa_sharpen_pipeline_layout);
    storage_layout(1, fsr4_encode_desc_layout, fsr4_encode_pipeline_layout, sizeof(u32));
    fsr4_encode_pipeline = compute(FSR4_ENCODE_COMP, *fsr4_encode_pipeline_layout);
    {
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        fsr4_decode_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data()}));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, sizeof(u32)};
        fsr4_decode_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*fsr4_decode_desc_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push}));
        fsr4_decode_pipeline = compute(FSR4_DECODE_COMP, *fsr4_decode_pipeline_layout);
    }
    {
        std::array<vk::DescriptorSetLayoutBinding, 3> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = i < 2 ? vk::DescriptorType::eCombinedImageSampler
                                                   : vk::DescriptorType::eStorageImage,
                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        fsr4_reactive_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data()}));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, 5 * sizeof(float)};
        fsr4_reactive_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*fsr4_reactive_desc_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push}));
        fsr4_linear_sampler = Check(device.createSamplerUnique({
            .magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge}));
        fsr4_reactive_pipeline = compute(FSR4_REACTIVE_COMP, *fsr4_reactive_pipeline_layout);
    }
    {
        std::array<vk::DescriptorSetLayoutBinding, 8> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            const bool is_sampler = (i < 4 || i == 7);
            bindings[i] = {.binding = i,
                .descriptorType = is_sampler ? vk::DescriptorType::eCombinedImageSampler
                                             : vk::DescriptorType::eStorageImage,
                .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        taa_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data()}));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, 64};
        taa_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*taa_desc_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push}));
        taa_sampler = Check(device.createSamplerUnique({
            .magFilter = vk::Filter::eNearest, .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge}));
        taa_pipeline = compute(TAA_COMP, *taa_pipeline_layout);
    }
}

void TemporalUpscaler::RecordTaa(vk::CommandBuffer cmdbuf, vk::ImageView color,
                                vk::ImageView depth, bool has_reactive) {
    // Make scene writes and the last storage-image history writes visible to sampled reads.
    const vk::MemoryBarrier2 inputs{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                         vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead |
                         vk::AccessFlagBits2::eShaderStorageWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,.pMemoryBarriers = &inputs});
    // Histories alternate between reads and writes. Queue ordering plus this dependency
    // protects both the previous write and a reused destination's previous read.
    // Also transition `opaque_image` from eUndefined -> eGeneral on the first TAA dispatch
    // after resource creation when `CaptureOpaque` hasn't run yet (closes VUID-09600 on binding 6).
    std::array<vk::ImageMemoryBarrier2, 3> barriers{};
    u32 barrier_count = 2u;
    for (u32 i = 0; i < 2u; ++i) {
        barriers[i] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite |
                             vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = reset ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = vk::Image(taa_history[i]),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    }
    if (!opaque_layout_general && opaque_image) {
        barriers[barrier_count++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = vk::Image(opaque_image),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        opaque_layout_general = true;
    }
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = barrier_count,
                             .pImageMemoryBarriers = barriers.data()});
    const bool use_reactive = has_reactive && bool(reactive_view);
    const std::array<vk::ImageView, 8> views{
        color, depth, *motion_view, *taa_history_views[1 - taa_next],
        *output_view, *taa_history_views[taa_next], *opaque_view,
        use_reactive ? *reactive_view : color};
    std::array<vk::DescriptorImageInfo, 8> infos{};
    std::array<vk::WriteDescriptorSet, 8> writes{};
    for (u32 i = 0; i < infos.size(); ++i) {
        const bool is_sampler = (i < 4 || i == 7);
        infos[i] = {.sampler = is_sampler ? *taa_sampler : vk::Sampler{},
                    .imageView = views[i], .imageLayout = vk::ImageLayout::eGeneral};
        writes[i] = {.dstBinding = i, .descriptorCount = 1,
            .descriptorType = is_sampler ? vk::DescriptorType::eCombinedImageSampler
                                         : vk::DescriptorType::eStorageImage,
            .pImageInfo = &infos[i]};
    }
    static const u32 taa_diag_mode = []() -> u32 {
        const char* env = std::getenv("BB_TAA_DIAGNOSTICS");
        return (env && env[0] != '\0') ? u32(std::clamp(std::atoi(env), 1, 3)) : 0u;
    }();
    struct Params {
        std::array<float, 2> jitter;
        u32 reset, pad;
        std::array<std::array<float, 4>, 3> depth;
    } params{jitter, reset ? 1u : 0u, taa_diag_mode,
             camera_motion.TaaDepthParameters()};
    // Default-ON modern TAA (Catmull-Rom bicubic history, YCoCg variance clipping, tonemapped
    // blending); BB_TOGGLE_FILE bits 51-54 remain available to disable individual stages for A/B.
    params.pad |= (BbToggle::Disabled(BbToggle::TaaTonemapBlend) ? 1u << 8 : 0u) |
                  (BbToggle::Disabled(BbToggle::TaaClip) ? 2u << 8 : 0u) |
                  (BbToggle::Disabled(BbToggle::TaaVariance) ? 4u << 8 : 0u) |
                  (BbToggle::Disabled(BbToggle::TaaFilter) ? 8u << 8 : 0u) |
                  (BbToggle::Disabled(BbToggle::TaaKeepNearerHistory) ? 16u << 8 : 0u) |
                  (use_reactive ? 1u << 16 : 0u);
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *taa_pipeline);
    if (params.pad & 0xffu) {
        static u32 diagnostic_frames = 0;
        if (diagnostic_frames++ < 16)
            std::printf("TAA diagnostic: reset=%u jitter=%.6f,%.6f mode=%u\n",
                        params.reset, jitter[0], jitter[1], params.pad);
    }
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *taa_pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*taa_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(params), &params);
    cmdbuf.dispatch((out_width + 7) / 8, (out_height + 7) / 8, 1);
    const auto& settings = BbSettings::Get();
    const float strength = std::clamp(settings.sharpness.load(), 0.0f, 2.0f);
    if (settings.sharpen && strength > 0.0f && !(params.pad & 0xffu)) {
        const vk::MemoryBarrier2 resolved{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &resolved});
        const std::array<vk::DescriptorImageInfo, 2> sharpen_infos{{
            {.imageView = *taa_history_views[taa_next], .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = *output_view, .imageLayout = vk::ImageLayout::eGeneral}}};
        std::array<vk::WriteDescriptorSet, 2> sharpen_writes{};
        for (u32 i = 0; i < sharpen_writes.size(); ++i)
            sharpen_writes[i] = {.dstBinding = i, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &sharpen_infos[i]};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *taa_sharpen_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                    *taa_sharpen_pipeline_layout, 0, sharpen_writes);
        cmdbuf.pushConstants(*taa_sharpen_pipeline_layout, vk::ShaderStageFlagBits::eCompute,
                             0, sizeof(strength), &strength);
        cmdbuf.dispatch((out_width + 7) / 8, (out_height + 7) / 8, 1);
    }
    taa_next = 1 - taa_next;
}

vk::ImageView TemporalUpscaler::EnsureUiStorageView() {
    if (!ui_storage_view && ui_image) {
        // The UI image's own format may be sRGB; compute passes write it through a UNORM view.
        ui_storage_view = Check(instance.GetDevice().createImageViewUnique({
            .image = vk::Image(ui_image),
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    }
    return ui_storage_view ? *ui_storage_view : vk::ImageView{};
}

void TemporalUpscaler::EnsureExtraSharpenLdrScratch(u32 w, u32 h) {
    if (extra_sharpen_ldr_width == w && extra_sharpen_ldr_height == h && extra_sharpen_ldr_image &&
        extra_sharpen_ldr_view) {
        return;
    }
    const auto device = instance.GetDevice();
    scheduler.DeferOperation([image = std::move(extra_sharpen_ldr_image),
                              view = std::move(extra_sharpen_ldr_view)]() mutable {
        view.reset();
        image.Destroy();
    });
    extra_sharpen_ldr_image = VideoCore::HostImage(device, instance.GetAllocator());
    extra_sharpen_ldr_image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
                 vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    extra_sharpen_ldr_view = Check(device.createImageViewUnique({
        .image = vk::Image(extra_sharpen_ldr_image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    extra_sharpen_ldr_width = w;
    extra_sharpen_ldr_height = h;
}

void TemporalUpscaler::ExtraSharpen(vk::Image target, bool ldr, u32 w, u32 h, bool full_strength) {
    const auto& settings = BbSettings::Get();
    const float strength = std::clamp(settings.sharpness.load(), 0.0f, 2.0f);
    // NGX DLSS 2.5.1+ removed internal sharpening, so DLSS/DLAA uses the full 0..2 range here
    // just like TAA and pre-UI LDR RCAS (`full_strength`). FSR 3/4 runs internal RCAS up to 1.0,
    // so only the excess above 1.0 is added here.
    const float amount = (full_strength || UseDlss()) ? strength : (strength - 1.0f);
    if (!settings.sharpen || amount <= 0.0f) {
        return;
    }
    if (!taa_sharpen_pipeline) {
        CreatePipelines();
    }
    const auto device = instance.GetDevice();
    // Native RGBA8 scratch path for LDR UNORM targets (avoids 56-126 MiB RGBA32F allocation and
    // format-converting blit when ExtraSharpen runs on ui_image in non-direct cases).
    if (ldr && target == vk::Image(ui_image) && ui_format == vk::Format::eR8G8B8A8Unorm) {
        const vk::ImageView target_view = EnsureUiStorageView();
        if (!target_view) {
            return;
        }
        EnsureExtraSharpenLdrScratch(w, h);
        scheduler.RecordCrumb({.name = "AMD RCAS sharpen (RGBA8)"},
                              [target, copy = vk::Image(extra_sharpen_ldr_image),
                               copy_view = *extra_sharpen_ldr_view, target_view, amount, w, h,
                               pipeline = *taa_sharpen_ldr_in_pipeline,
                               layout = *taa_sharpen_pipeline_layout](vk::CommandBuffer cmdbuf) {
            const auto image_barrier = [&](vk::Image image, vk::ImageLayout old_layout,
                                           vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                                           vk::PipelineStageFlags2 dst, vk::AccessFlags2 dst_access) {
                const vk::ImageMemoryBarrier2 b{
                    .srcStageMask = src,
                    .srcAccessMask = src_access,
                    .dstStageMask = dst,
                    .dstAccessMask = dst_access,
                    .oldLayout = old_layout,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .image = image,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
            };
            constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
            constexpr auto rw = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
            image_barrier(target, vk::ImageLayout::eGeneral, all, rw,
                          vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead);
            image_barrier(copy, vk::ImageLayout::eUndefined, all, rw,
                          vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
            const vk::ImageCopy region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .extent = {w, h, 1},
            };
            cmdbuf.copyImage(target, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral,
                             region);
            image_barrier(copy, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eCopy,
                          vk::AccessFlagBits2::eTransferWrite,
                          vk::PipelineStageFlagBits2::eComputeShader,
                          vk::AccessFlagBits2::eShaderStorageRead);
            image_barrier(target, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eCopy,
                          vk::AccessFlagBits2::eTransferRead,
                          vk::PipelineStageFlagBits2::eComputeShader,
                          vk::AccessFlagBits2::eShaderStorageWrite);
            const std::array<vk::DescriptorImageInfo, 2> infos{{
                {.imageView = copy_view, .imageLayout = vk::ImageLayout::eGeneral},
                {.imageView = target_view, .imageLayout = vk::ImageLayout::eGeneral}}};
            std::array<vk::WriteDescriptorSet, 2> writes{};
            for (u32 i = 0; i < writes.size(); ++i)
                writes[i] = {.dstBinding = i,
                             .descriptorCount = 1,
                             .descriptorType = vk::DescriptorType::eStorageImage,
                             .pImageInfo = &infos[i]};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(amount),
                                 &amount);
            cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
            image_barrier(target, vk::ImageLayout::eGeneral,
                          vk::PipelineStageFlagBits2::eComputeShader,
                          vk::AccessFlagBits2::eShaderStorageWrite, all, rw);
        });
        scheduler.BumpDescriptorStateEpoch();
        return;
    }
    if (extra_sharpen_width != w || extra_sharpen_height != h) {
        // Submitted work may still read the old copy: destroyed once the GPU is past it. (A
        // Finish() here submitted the command buffer Run() goes on recording into.)
        scheduler.DeferOperation([image = std::move(extra_sharpen_image),
                                  view = std::move(extra_sharpen_view)]() mutable {
            view.reset();
            image.Destroy();
        });
        extra_sharpen_image = VideoCore::HostImage(device, instance.GetAllocator());
        extra_sharpen_image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR32G32B32A32Sfloat,
            .extent = {w, h, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        extra_sharpen_view = Check(device.createImageViewUnique({
            .image = vk::Image(extra_sharpen_image), .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32G32B32A32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        extra_sharpen_width = w;
        extra_sharpen_height = h;
    }
    vk::ImageView target_view = ldr ? EnsureUiStorageView() : *output_view;
    if (!target_view) {
        return;
    }
    // bbport: the commands are recorded through the scheduler (a recording thread for FSR 3).
    scheduler.RecordCrumb({.name = "AMD RCAS sharpen"}, [target, copy = vk::Image(extra_sharpen_image),
                      copy_view = *extra_sharpen_view, target_view, amount, w, h,
                      pipeline = ldr ? *taa_sharpen_ldr_pipeline : *taa_sharpen_pipeline,
                      layout = *taa_sharpen_pipeline_layout](vk::CommandBuffer cmdbuf) {
        const auto image_barrier = [&](vk::Image image, vk::ImageLayout old_layout,
                                       vk::PipelineStageFlags2 src, vk::AccessFlags2 src_access,
                                       vk::PipelineStageFlags2 dst, vk::AccessFlags2 dst_access) {
            const vk::ImageMemoryBarrier2 b{
                .srcStageMask = src, .srcAccessMask = src_access,
                .dstStageMask = dst, .dstAccessMask = dst_access,
                .oldLayout = old_layout, .newLayout = vk::ImageLayout::eGeneral,
                .image = image, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
        };
        constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
        constexpr auto rw = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        image_barrier(target, vk::ImageLayout::eGeneral, all, rw,
                      vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferRead);
        image_barrier(copy, vk::ImageLayout::eUndefined, all, rw,
                      vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferWrite);
        const vk::ImageBlit region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{}, vk::Offset3D{s32(w), s32(h), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        cmdbuf.blitImage(target, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral,
                         region, vk::Filter::eNearest);
        image_barrier(copy, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eBlit,
                      vk::AccessFlagBits2::eTransferWrite,
                      vk::PipelineStageFlagBits2::eComputeShader,
                      vk::AccessFlagBits2::eShaderStorageRead);
        image_barrier(target, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eBlit,
                      vk::AccessFlagBits2::eTransferRead,
                      vk::PipelineStageFlagBits2::eComputeShader,
                      vk::AccessFlagBits2::eShaderStorageWrite);
        const std::array<vk::DescriptorImageInfo, 2> infos{{
            {.imageView = copy_view, .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = target_view, .imageLayout = vk::ImageLayout::eGeneral}}};
        std::array<vk::WriteDescriptorSet, 2> writes{};
        for (u32 i = 0; i < writes.size(); ++i)
            writes[i] = {.dstBinding = i, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[i]};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(amount), &amount);
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        image_barrier(target, vk::ImageLayout::eGeneral,
                      vk::PipelineStageFlagBits2::eComputeShader,
                      vk::AccessFlagBits2::eShaderStorageWrite, all, rw);
    });
    scheduler.BumpDescriptorStateEpoch();
}

void TemporalUpscaler::RecordDebugOverlay(vk::Image target, bool ldr, u32 ow, u32 oh,
                                          bool has_reactive) {
    auto& settings = BbSettings::Get();
    const int debug_view = settings.debug_view.load(std::memory_order_relaxed);
    const bool want_reactive_dbg =
        (debug_view == BbSettings::DebugReactive || BbToggle::Disabled(1u << 28)) && ReactiveOn();
    if (want_reactive_dbg) {
        settings.dbg_reactive_status.store(has_reactive ? 1u : 2u, std::memory_order_relaxed);
        static u8 last_logged_state = 0u;
        const u8 cur_state = has_reactive ? 1u : 2u;
        if (cur_state != last_logged_state) {
            last_logged_state = cur_state;
            std::printf("Upscaler: Show mask (debug) -> %s (opaque=%d mask_ready=%d %ux%u -> %ux%u)\n",
                        has_reactive ? "ACTIVE (blended VFX captured)" : "EMPTY (no blended VFX in frame)",
                        int(opaque_valid), int(mask_ready), width, height, ow, oh);
        }
    } else {
        settings.dbg_reactive_status.store(0u, std::memory_order_relaxed);
    }
    const u32 mode = want_reactive_dbg ? (has_reactive ? 1u : 3u)
                     : debug_view == BbSettings::DebugMotion ? 2u
                                                             : 0u;
    if (mode == 0u || !target || ow == 0 || oh == 0 || !motion_view || !reactive_view) {
        return;
    }
    if (!debug_pipeline) {
        CreatePipelines();
    }
    const vk::ImageView target_view = ldr ? EnsureUiStorageView() : *output_view;
    if (!target_view) {
        return;
    }
    const vk::ImageView objects = camera_motion.ObjectMotionView();
    const vk::ImageView dummy_objects = camera_motion.DummyObjectMotionView();
    const vk::ImageView objects_view = objects ? objects : (dummy_objects ? dummy_objects : *motion_view);
    const vk::Image reactive_img = vk::Image(reactive_image);
    const vk::ImageView mask_view = *reactive_view;
    const vk::ImageView mv_view = *motion_view;
    const vk::Pipeline pipeline = ldr ? *debug_ldr_pipeline : *debug_pipeline;
    const vk::PipelineLayout layout = *debug_pipeline_layout;

    scheduler.RecordCrumb({.name = "Upscaler debug overlay"}, [=](vk::CommandBuffer cmdbuf) {
        constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
        constexpr auto compute = vk::PipelineStageFlagBits2::eComputeShader;
        constexpr auto mem_rw =
            vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        const vk::ImageMemoryBarrier2 pre_target{
            .srcStageMask = all,
            .srcAccessMask = mem_rw,
            .dstStageMask = compute,
            .dstAccessMask =
                vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = target,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        if (!has_reactive) {
            const vk::ImageMemoryBarrier2 pre_mask{
                .srcStageMask = all,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = compute,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = reactive_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            const std::array<vk::ImageMemoryBarrier2, 2> pre{pre_target, pre_mask};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = pre.data()});
        } else {
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pre_target});
        }
        const vk::DescriptorImageInfo scene_info{.imageView = target_view,
                                                 .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mask_info{.imageView = mask_view,
                                                .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo motion_info{.imageView = mv_view,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo objects_info{.imageView = objects_view,
                                                   .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 4> writes{{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &scene_info},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &mask_info},
            {.dstBinding = 2,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &motion_info},
            {.dstBinding = 3,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &objects_info},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(mode), &mode);
        cmdbuf.dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
        const vk::ImageMemoryBarrier2 post_target{
            .srcStageMask = compute,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = all,
            .dstAccessMask = mem_rw,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = target,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &post_target});
    });
    scheduler.BumpDescriptorStateEpoch();
}

vk::Image TemporalUpscaler::RunLdrRcasDirect(vk::ImageView src_view, vk::ImageView dst_view, u32 w,
                                             u32 h, float amount_override) {
    const auto& settings = BbSettings::Get();
    const float amount =
        amount_override >= 0.0f
            ? std::clamp(amount_override, 0.0f, 2.0f)
            : std::clamp(settings.sharpness.load(std::memory_order_relaxed), 0.0f, 2.0f);
    if ((amount_override < 0.0f &&
         (!settings.sharpen.load(std::memory_order_relaxed) || amount <= 0.0f)) ||
        !src_view || w == 0 || h == 0) {
        return {};
    }
    if (!taa_sharpen_ldr_in_pipeline) {
        CreatePipelines();
    }
    const bool direct_to_target = bool(dst_view);
    vk::Image scratch_img{};
    if (!direct_to_target) {
        EnsureExtraSharpenLdrScratch(w, h);
        scratch_img = vk::Image(extra_sharpen_ldr_image);
        dst_view = *extra_sharpen_ldr_view;
    }
    scheduler.RecordCrumb({.name = direct_to_target ? "AMD RCAS pre-UI LDR (direct)"
                                                    : "AMD RCAS pre-UI LDR (RGBA8)"},
                          [src_view, dst_view, scratch_img, direct_to_target, amount, w, h,
                           pipeline = *taa_sharpen_ldr_in_pipeline,
                           layout = *taa_sharpen_pipeline_layout](vk::CommandBuffer cmdbuf) {
        if (!direct_to_target) {
            const vk::ImageMemoryBarrier2 prep{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy |
                                vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = scratch_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &prep});
        }
        const std::array<vk::DescriptorImageInfo, 2> infos{{
            {.imageView = src_view, .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = dst_view, .imageLayout = vk::ImageLayout::eGeneral}}};
        const std::array<vk::WriteDescriptorSet, 2> writes{{
            {.dstBinding = 0, .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[0]},
            {.dstBinding = 1, .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[1]}}};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(amount), &amount);
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        if (!direct_to_target) {
            const vk::ImageMemoryBarrier2 done{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = scratch_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &done});
        }
    });
    scheduler.BumpDescriptorStateEpoch();
    return direct_to_target ? vk::Image{} : scratch_img;
}

vk::Image TemporalUpscaler::RunLdrRcas(vk::Image src_img, vk::ImageLayout src_layout, u32 w,
                                       u32 h) {
    const auto& settings = BbSettings::Get();
    const float amount = std::clamp(settings.sharpness.load(std::memory_order_relaxed), 0.0f, 2.0f);
    if (!settings.sharpen.load(std::memory_order_relaxed) || amount <= 0.0f || w == 0 || h == 0) {
        return {};
    }
    if (!taa_sharpen_ldr_pipeline) {
        CreatePipelines();
    }
    const auto device = instance.GetDevice();
    if (extra_sharpen_width != w || extra_sharpen_height != h) {
        scheduler.DeferOperation([image = std::move(extra_sharpen_image),
                                  view = std::move(extra_sharpen_view)]() mutable {
            view.reset();
            image.Destroy();
        });
        extra_sharpen_image = VideoCore::HostImage(device, instance.GetAllocator());
        extra_sharpen_image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR32G32B32A32Sfloat,
            .extent = {w, h, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        extra_sharpen_view = Check(device.createImageViewUnique({
            .image = vk::Image(extra_sharpen_image), .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32G32B32A32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        extra_sharpen_width = w;
        extra_sharpen_height = h;
    }
    EnsureExtraSharpenLdrScratch(w, h);
    scheduler.RecordCrumb({.name = "AMD RCAS pre-UI LDR"},
                          [src_img, src_layout, copy = vk::Image(extra_sharpen_image),
                           copy_view = *extra_sharpen_view,
                           dst = vk::Image(extra_sharpen_ldr_image),
                           dst_view = *extra_sharpen_ldr_view, amount, w, h,
                           pipeline = *taa_sharpen_ldr_pipeline,
                           layout = *taa_sharpen_pipeline_layout](vk::CommandBuffer cmdbuf) {
        const auto image_barrier = [&](vk::Image image, vk::ImageLayout old_layout,
                                       vk::ImageLayout new_layout, vk::PipelineStageFlags2 src,
                                       vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_st,
                                       vk::AccessFlags2 dst_access) {
            const vk::ImageMemoryBarrier2 b{
                .srcStageMask = src, .srcAccessMask = src_access,
                .dstStageMask = dst_st, .dstAccessMask = dst_access,
                .oldLayout = old_layout, .newLayout = new_layout,
                .image = image, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
        };
        constexpr auto all = vk::PipelineStageFlagBits2::eAllCommands;
        constexpr auto rw = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        if (src_layout == vk::ImageLayout::eGeneral) {
            image_barrier(src_img, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral, all, rw,
                          vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferRead);
        }
        image_barrier(copy, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, all, rw,
                      vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferWrite);
        const vk::ImageBlit region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{}, vk::Offset3D{s32(w), s32(h), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        cmdbuf.blitImage(src_img, src_layout, copy, vk::ImageLayout::eGeneral, region,
                         vk::Filter::eNearest);
        image_barrier(copy, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral,
                      vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferWrite,
                      vk::PipelineStageFlagBits2::eComputeShader,
                      vk::AccessFlagBits2::eShaderStorageRead);
        image_barrier(dst, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, all, rw,
                      vk::PipelineStageFlagBits2::eComputeShader,
                      vk::AccessFlagBits2::eShaderStorageWrite);
        const std::array<vk::DescriptorImageInfo, 2> infos{{
            {.imageView = copy_view, .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = dst_view, .imageLayout = vk::ImageLayout::eGeneral}}};
        std::array<vk::WriteDescriptorSet, 2> writes{};
        for (u32 i = 0; i < writes.size(); ++i)
            writes[i] = {.dstBinding = i, .descriptorCount = 1,
                .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[i]};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(amount), &amount);
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        image_barrier(dst, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral,
                      vk::PipelineStageFlagBits2::eComputeShader,
                      vk::AccessFlagBits2::eShaderStorageWrite,
                      vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead);
    });
    scheduler.BumpDescriptorStateEpoch();
    return vk::Image(extra_sharpen_ldr_image);
}

bool TemporalUpscaler::OnBlendedSceneDraw() {
    // The mask is opt-in (menu, BB_REACTIVE=1): on Bloodborne's thin mist it trades trails for
    // jitter shimmer, which looked worse. Toggle 1 << 27 switches it off.
    if (snapshot_taken || !scene_color || !Active() || !ReactiveOn()) {
        return false;
    }
    snapshot_taken = true;
    auto& color = texture_cache.GetImage(scene_color);
    // With a live preset the scene is in the reduced proxy: the mask and the FSR context
    // must use that size, or each frame would recreate the context (native <-> reduced).
    const bool reduced = ReducedScene(color);
    const u32 src_ow = color.info.size.width, src_oh = color.info.size.height;
    const u32 out_w = Scaled() ? target_width : src_ow;
    const u32 out_h = Scaled() ? target_height : src_oh;
    // Scaled presets: the scene fills the top-left of its aligned targets (see RunScaled).
    const auto scene = Scaled() ? SceneSize(src_ow, src_oh) : std::array<u32, 2>{src_ow, src_oh};
    const u32 src_w = reduced ? scene_targets.Size().width : scene[0];
    const u32 src_h = reduced ? scene_targets.Size().height : scene[1];
    u32 w = src_w;
    u32 h = src_h;
    if (!reduced && scaled_session && depth_blit) {
        const auto req = SceneResolution::ForPreset(applied_preset, {out_w, out_h});
        if (req.width > 0 && req.height > 0 && req.width <= src_w && req.height <= src_h) {
            w = req.width;
            h = req.height;
        }
    }
    if (w == 0 || h == 0 || out_w == 0 || out_h == 0 || w > out_w || h > out_h) {
        return false;
    }
    if (color.info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        !(color.usage_flags & vk::ImageUsageFlagBits::eTransferSrc)) {
        return false;
    }
    // NativePostFX runs temporal upscaling on Linear HDR before tonemap even on scaled presets;
    // keep `hdr` identical to RunPrePostHdr() so Reactive mask does not thrash context_hdr every frame!
    const bool hdr_ctx = !Scaled() || BbSettings::NativePostFxActive();
    if (!EnsureResources(w, h, out_w, out_h, hdr_ctx)) {
        failed = true;
        return false;
    }
    scheduler.EndRendering();
    vk::Image source = color.GetImage();
    vk::ImageLayout source_layout = vk::ImageLayout::eTransferSrcOptimal;
    if (reduced) {
        VideoCore::ImageViewInfo ci;
        ci.format = color.info.pixel_format;
        source = scene_targets.Read(scene_color, ci, vk::PipelineStageFlagBits2::eTransfer,
                                    vk::AccessFlagBits2::eTransferRead).image;
        source_layout = vk::ImageLayout::eGeneral;
    } else {
        runtime.Transit(&color, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
    }
    const vk::Image opaque = vk::Image(opaque_image);
    const bool need_blit = (w != src_w || h != src_h);
    const vk::ImageCopy copy_region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .extent = {w, h, 1},
    };
    const vk::ImageBlit blit_region{
        .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(src_w), s32(src_h), 1}},
        .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
    };
    // On the recording thread: direct recording here would move the rest of the scene there.
    scheduler.Record([opaque, source, source_layout, need_blit, copy_region,
                      blit_region](vk::CommandBuffer cmdbuf) {
        const auto to_general = [&](vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                                    vk::ImageLayout old_layout, vk::PipelineStageFlags2 dst_stage,
                                    vk::AccessFlags2 dst_access) {
            const vk::ImageMemoryBarrier2 barrier{
                .srcStageMask = src_stage,
                .srcAccessMask = src_access,
                .dstStageMask = dst_stage,
                .dstAccessMask = dst_access,
                .oldLayout = old_layout,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = opaque,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        };
        // The previous frame's mask pass read it: wait for that before overwriting.
        to_general(vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eNone,
                   vk::ImageLayout::eUndefined, vk::PipelineStageFlagBits2::eTransfer,
                   vk::AccessFlagBits2::eTransferWrite);
        if (need_blit) {
            cmdbuf.blitImage(source, source_layout, opaque, vk::ImageLayout::eGeneral, blit_region,
                             vk::Filter::eLinear);
        } else {
            cmdbuf.copyImage(source, source_layout, opaque, vk::ImageLayout::eGeneral, copy_region);
        }
        to_general(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                   vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                   vk::AccessFlagBits2::eShaderRead);
    });
    opaque_valid = true;
    opaque_layout_general = true;
    return true;
}

bool TemporalUpscaler::OnSceneComposite() {
    if (!opaque_valid || mask_ready || failed || !ReactiveOn()) {
        return false;
    }
    auto& color = texture_cache.GetImage(scene_color);
    const bool reduced = ReducedScene(color);
    const auto scene = Scaled() ? SceneSize(color.info.size.width, color.info.size.height)
                                : std::array<u32, 2>{color.info.size.width, color.info.size.height};
    const u32 w = reduced ? scene_targets.Size().width : scene[0];
    const u32 h = reduced ? scene_targets.Size().height : scene[1];
    if (w != width || h != height || !(color.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        return false;
    }
    scheduler.EndRendering();
    if (reduced) {
        VideoCore::ImageViewInfo ci;
        ci.format = color.info.pixel_format;
        const auto proxy = scene_targets.Read(scene_color, ci);
        mask_ready = RecordReactive(proxy.view);
        return true;
    }
    // S6-3: Reuse TextureCache's persistent cached ImageView on `color` (zero per-frame
    // vkCreateImageView / DeferOperation(vkDestroyImageView) churn, automatic eviction lifetime).
    VideoCore::ImageViewInfo color_vi{};
    color_vi.format = vk::Format::eR16G16B16A16Sfloat;
    const vk::ImageView color_view = *color.FindView(color_vi).image_view;
    runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    mask_ready = RecordReactive(color_view);
    return true;
}

bool TemporalUpscaler::RecordReactive(vk::ImageView color_view) {
    if (!opaque_valid || !ReactiveOn()) {
        return false;
    }
    const vk::Image reactive = vk::Image(reactive_image);
    const vk::ImageView opaque = *opaque_view, mask = *reactive_view;
    const vk::Pipeline pipeline = *reactive_pipeline;
    const vk::PipelineLayout layout = *reactive_pipeline_layout;
    const u32 w = width, h = height;
    // Relative color change times the scale (default 1), zero below the threshold (0.2), at
    // most the maximum (0.9, never fully reactive) — the defaults of AMD's mask generator.
    const auto& settings = BbSettings::Get();
    const std::array<float, 3> params{settings.reactive_scale, settings.reactive_max,
                                      settings.reactive_threshold};
    scheduler.RecordCrumb({.name = "TAA reactive mask"}, [=](vk::CommandBuffer cmdbuf) {
        const vk::ImageMemoryBarrier2 to_write{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = reactive,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_write});
        const vk::DescriptorImageInfo opaque_info{.imageView = opaque,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo scene_info{.imageView = color_view,
                                                 .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mask_info{.imageView = mask,
                                                .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 3> writes = {{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &opaque_info},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &scene_info},
            {.dstBinding = 2,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &mask_info},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0,
                                    writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(params), params.data());
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        const vk::ImageMemoryBarrier2 to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = reactive,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    });
    scheduler.BumpDescriptorStateEpoch();
    return true;
}

void TemporalUpscaler::Run() {
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
    if (auto* profiler = GpuProfiler::Get()) {
        const auto eff = BbSettings::EffectiveUpscaler();
        const char* label =
            eff == BbSettings::UpscalerDlss     ? "upscaler Run (DLSS/DLAA)"
            : eff == BbSettings::UpscalerFsr411 ? "upscaler Run (FSR 4.1.1)"
            : eff == BbSettings::UpscalerFsr4   ? "upscaler Run (FSR 4)"
            : eff == BbSettings::UpscalerTaa    ? "upscaler Run (TAA/SMAA)"
                                                : "upscaler Run (FSR 3.1)";
        profiler->Mark(0xF5A0'0000ull ^ std::hash<std::string_view>{}(label),
                       [label] { return std::string{label}; });
    }
    auto& color = texture_cache.GetImage(scene_color);
    auto& depth = texture_cache.GetImage(camera_motion.Depth());
    const u32 ow = color.info.size.width, oh = color.info.size.height;
    const bool reduced = ReducedScene(color) && scene_targets.EligibleScene(depth);
    const u32 w = reduced ? scene_targets.Size().width : ow;
    const u32 h = reduced ? scene_targets.Size().height : oh;
    if (color.info.pixel_format != vk::Format::eR16G16B16A16Sfloat ||
        depth.info.size.width != ow || depth.info.size.height != oh ||
        !(color.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
        return;
    }
    if (!EnsureResources(w, h, ow, oh, true)) {
        failed = true;
        return;
    }
    const auto depth_format = depth.info.pixel_format;
    const auto depth_view =
        CachedView(depth, depth_format, vk::ImageAspectFlagBits::eDepth);
    const auto color_view =
        CachedView(color, vk::Format::eR16G16B16A16Sfloat, vk::ImageAspectFlagBits::eColor);

    scheduler.EndRendering();
    runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    vk::Image input_color = color.GetImage(), input_depth = depth.GetImage();
    vk::ImageView input_color_view = color_view, input_depth_view = depth_view;
    if (reduced) {
        VideoCore::ImageViewInfo ci;
        ci.format = color.info.pixel_format;
        const auto c = scene_targets.Read(scene_color, ci);
        ci.format = depth.info.pixel_format;
        const auto d = scene_targets.Read(camera_motion.Depth(), ci);
        input_color = c.image;
        input_depth = d.image;
        input_color_view = c.view;
        input_depth_view = d.view;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    const Breadcrumbs::Scope crumb{cmdbuf, scheduler.CrumbStream(), "TAA"};

    const auto own_barrier = [&](vk::Image image, vk::ImageLayout old_layout,
                                 vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                                 vk::ImageLayout new_layout, vk::PipelineStageFlags2 dst_stage,
                                 vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = old_layout,
            .newLayout = new_layout,
            .image = image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    };
    const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
    const auto rw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    // Previous contents are not needed: the layouts start from undefined every frame.
    own_barrier(vk::Image(motion_image), vk::ImageLayout::eUndefined, compute,
                vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral, compute,
                vk::AccessFlagBits2::eShaderWrite);
    own_barrier(vk::Image(output_image), vk::ImageLayout::eUndefined, compute,
                vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral, compute, rw);

    camera_motion.RecordMotion(input_depth_view, *motion_view, w, h);
    own_barrier(vk::Image(motion_image), vk::ImageLayout::eGeneral, compute,
                vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral, compute,
                vk::AccessFlagBits2::eShaderRead);

    const bool has_reactive = mask_ready || RecordReactive(input_color_view);

    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - last_frame).count();
    if (frame_ms <= 0.0f || frame_ms > 200.0f) {
        frame_ms = 16.6f;
    }
    last_frame = now;

    bool dispatched = false;
    if (BbSettings::EffectiveUpscaler() == BbSettings::UpscalerTaa) {
        RecordTaa(cmdbuf, input_color_view, input_depth_view, has_reactive);
        dispatched = true;
    } else if (UseFsr4()) {
        dispatched = RecordFsr4(cmdbuf, {input_color, input_color_view, w, h},
                                {input_depth, input_depth_view, w, h, depth_format}, w, h, ow, oh,
                                frame_ms);
        if (dispatched && has_reactive) {
            RecordFsr4Reactive(cmdbuf, input_color_view, w, h, ow, oh);
        }
    } else if (UseDlss()) {
        dispatched = RecordDlss(
            cmdbuf,
            {input_color, input_color_view, color.info.pixel_format, vk::ImageAspectFlagBits::eColor, w, h},
            {input_depth, input_depth_view, depth_format, vk::ImageAspectFlagBits::eDepth, w, h}, w, h,
            ow, oh, frame_ms, true);
    } else {
        FfxVkPortableUpscaleDispatchInfo info{};
        info.structSize = sizeof(info);
        info.commandBuffer = cmdbuf;
        info.color = Describe(input_color, color.info.pixel_format, w, h,
                              color.usage_flags, vk::ImageAspectFlagBits::eColor,
                              FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        info.depth = Describe(input_depth, depth_format, w, h, depth.usage_flags,
                              vk::ImageAspectFlagBits::eDepth,
                              FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        info.motionVectors = Describe(vk::Image(motion_image), vk::Format::eR16G16Sfloat, w, h,
                                      vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                                      vk::ImageAspectFlagBits::eColor,
                                      FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        info.output = Describe(vk::Image(output_image), vk::Format::eR16G16B16A16Sfloat, ow, oh,
                               vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                                   vk::ImageUsageFlagBits::eTransferSrc,
                               vk::ImageAspectFlagBits::eColor,
                               FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
        // Optional inputs, absent: a described but null image.
        info.exposure.structSize = sizeof(info.exposure);
        info.reactiveMask.structSize = sizeof(info.reactiveMask);
        if (has_reactive) {
            info.reactiveMask = Describe(vk::Image(reactive_image), vk::Format::eR8Unorm, w, h,
                                         vk::ImageUsageFlagBits::eStorage |
                                             vk::ImageUsageFlagBits::eSampled,
                                         vk::ImageAspectFlagBits::eColor,
                                         FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
        }
        info.transparencyAndCompositionMask.structSize = sizeof(info.transparencyAndCompositionMask);
        // Toggle 1 << 26 (tests): the opposite sign convention for FSR.
        const float sign = BbToggle::Disabled(1u << 26) ? -1.0f : 1.0f;
        info.jitterOffset = {sign * jitter[0], sign * jitter[1]};
        info.motionVectorScale = {1.0f, 1.0f};
        info.renderSize = {w, h};
        info.outputSize = {ow, oh};
        info.frameTimeMilliseconds = frame_ms;
        info.preExposure = 1.0f;
        info.cameraNear = camera_motion.Near();
        info.cameraFar = 3000.0f;
        info.cameraVerticalFovRadians = camera_motion.VerticalFov();
        info.viewSpaceToMeters = 1.0f;
        // RCAS strength 0..1 (menu, BB_FSR_SHARPNESS); jitter at 1:1 softens the image slightly.
        // AMD's RCAS ends at 1; ExtraSharpen adds the rest of the menu's 0..2.
        info.sharpness = std::min(BbSettings::Get().sharpness.load(), 1.0f);
        info.enableSharpening = BbSettings::Get().sharpen ? VK_TRUE : VK_FALSE;
        info.reset = reset ? VK_TRUE : VK_FALSE;
        info.frameId = frame_id++;
    
        FfxVkPortableUpscaleCreateInfo create_info{};
        create_info.structSize = sizeof(create_info);
        create_info.flags = FFX_VK_PORTABLE_CONTEXT_HDR_COLOR_INPUT | FFX_VK_PORTABLE_CONTEXT_AUTO_EXPOSURE;
        create_info.maxRenderSize = {w, h};
        create_info.maxOutputSize = {ow, oh};
        if (const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&create_info, &info)) {
            static bool printed = false;
            if (!printed) {
                printed = true;
                PrintIssues("dispatch", issues);
            }
            failed = true;
        } else if (ffxVkPortableUpscaleContextRecordDispatch(context, &info) !=
                   FFX_VK_PORTABLE_OK) {
            std::printf("Upscaler: FSR 3 dispatch failed\n");
            failed = true;
        } else {
            dispatched = true;
        }
    }
    if (dispatched) {
        reset = false;
        dispatched_last_frame = true;
        if (BbSettings::EffectiveUpscaler() != BbSettings::UpscalerTaa) {
            ExtraSharpen(vk::Image(output_image), false, ow, oh);
        }
        // bbport: BB_DUMP_TRIGGER on this (HDR scene color) path too: the upscaler's inputs and
        // its result, for ghosting and history checks (tools/dump_view.py).
        if (const int dump = DumpFrame(); dump >= 0) {
            camera_motion.PrintState(dump);
            const vk::Format format = color.info.pixel_format;
            const bool rgba16f = format == vk::Format::eR16G16B16A16Sfloat;
            const bool r11g11b10 = format == vk::Format::eB10G11R11UfloatPack32;
            if (rgba16f || r11g11b10) {
                DumpImages(instance, scheduler, cmdbuf, dump,
                           {{input_color, w, h, rgba16f ? 8u : 4u, "input",
                             rgba16f ? "rgba16f" : "r11g11b10f"}});
            }
            DumpImages(instance, scheduler, cmdbuf, dump,
                       {{vk::Image(motion_image), w, h, 4, "motion", "rg16f"},
                        {vk::Image(output_image), ow, oh, 8, "output", "rgba16f"}});
            DumpImages(instance, scheduler, cmdbuf, dump,
                       {{input_depth, w, h, 4, "depth", "f32", vk::ImageAspectFlagBits::eDepth}});
            if (const auto object = camera_motion.ObjectMotionImage(w, h); object) {
                DumpImages(instance, scheduler, cmdbuf, dump,
                           {{object, w, h, 8, "objects", "rg32ui"}});
            }
        }
        // The result replaces the scene color's RGB (its alpha carries data for the post).
        own_barrier(vk::Image(output_image), vk::ImageLayout::eGeneral, compute,
                    vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral, compute,
                    vk::AccessFlagBits2::eShaderRead);
        runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
        runtime.FlushBarriers();
        const vk::DescriptorImageInfo out_info{.imageView = *output_view,
                                               .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo scene_info{.imageView = color_view,
                                                 .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo mask_info{.imageView = *reactive_view,
                                                .imageLayout = vk::ImageLayout::eGeneral};
        // Sampled for the debug view only; fall back to the 1x1 RG32UI dummy view.
        const vk::ImageView objects = camera_motion.ObjectMotionView();
        const vk::ImageView dummy_objects = camera_motion.DummyObjectMotionView();
        const vk::DescriptorImageInfo motion_info{.imageView = *motion_view,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo objects_info{
            .imageView = objects ? objects : (dummy_objects ? dummy_objects : *motion_view),
            .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 5> writes = {{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &out_info},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &scene_info},
            {.dstBinding = 2,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &mask_info},
            {.dstBinding = 3,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &motion_info},
            {.dstBinding = 4,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &objects_info},
        }};
        // Debug (menu or toggle 1 << 28): the reactive mask in red over a darkened frame;
        // or the motion vectors (menu).
        const int debug_view = BbSettings::Get().debug_view;
        const u32 mode = has_reactive && (debug_view == BbSettings::DebugReactive ||
                                          BbToggle::Disabled(1u << 28))
                             ? 1
                         : debug_view == BbSettings::DebugMotion ? 2
                                                                 : 0;
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *merge_pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *merge_pipeline_layout, 0,
                                    writes);
        cmdbuf.pushConstants(*merge_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(mode), &mode);
        cmdbuf.dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
    }
    scheduler.BumpDescriptorStateEpoch();
}

vk::ImageView TemporalUpscaler::CachedView(const VideoCore::Image& image, vk::Format format,
                                           vk::ImageAspectFlags aspect) {
    const vk::Image handle = image.GetImage();
    ViewEntry* oldest = &view_cache[0];
    for (auto& entry : view_cache) {
        if (entry.view && entry.image == handle && entry.uid == image.image_uid &&
            entry.format == format && entry.aspect == aspect) {
            entry.last_use = ++view_uses;
            return entry.view;
        }
        if (entry.last_use < oldest->last_use) {
            oldest = &entry;
        }
    }
    const auto device = instance.GetDevice();
    if (oldest->view) {
        scheduler.DeferOperation([device, view = oldest->view] { device.destroyImageView(view); });
    }
    *oldest = {
        .image = handle,
        .uid = image.image_uid,
        .format = format,
        .aspect = aspect,
        .view = Check(device.createImageView({
            .image = handle,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        })),
        .last_use = ++view_uses,
    };
    return oldest->view;
}

} // namespace Vulkan

namespace Vulkan {

std::array<u32, 2> TemporalUpscaler::SceneSize(u32 w, u32 h) const {
    if (!scaled_session) return {render_width, render_height};
    // The game's own render size (scene constants); BB_RENDER_RES until the first camera.
    auto size = camera_motion.RenderSize();
    if (size[0] == 0 || size[1] == 0) {
        size = {render_width, render_height};
    }
    return {std::min(size[0], w), std::min(size[1], h)};
}

float TemporalUpscaler::SceneMipBias() const {
    if (!Active() || BbToggle::Disabled(BbToggle::SceneMipBias)) return 0.0f;
    const int up = BbSettings::EffectiveUpscaler();
    if (up == BbSettings::UpscalerTaa) {
        const float render = float(BbSettings::Get().active_render_width.load());
        const float output = float(Scaled() ? target_width : 1920u);
        const float base =
            (render > 0.0f && render < output) ? std::log2(render / output) : 0.0f;
        const float raw = BbSettings::Get().upscaler_mip_bias.load(std::memory_order_relaxed);
        const float extra = BbSettings::IsUpscalerMipBiasAuto(raw)
                                ? -0.35f
                                : BbSettings::QuantizeUpscalerMipBias(raw);
        return std::max(-2.0f, base + extra);
    }
    const float render = float(BbSettings::Get().active_render_width.load());
    const float output = float(Scaled() ? target_width : 1920u);
    if (render <= 0.0f) return 0.0f;
    const bool upscaling = render < output;
    const float base = upscaling ? std::log2(render / output) : 0.0f;
    const float raw = BbSettings::Get().upscaler_mip_bias.load(std::memory_order_relaxed);
    float extra = 0.0f;
    if (BbSettings::IsUpscalerMipBiasAuto(raw)) {
        if (!upscaling) return 0.0f;
        // NVIDIA DLSS (§3.5.3) & AMD FSR 4 programming guides recommend log2(r/o) - 1.0
        // for ML temporal super-resolution; FSR 3.1 uses -0.5 to avoid thin-fence shimmer.
        const bool ml_upscaler = UseDlss() || (BbSettings::IsFsr4(up) && !fsr4_failed);
        extra = ml_upscaler ? -1.0f : -0.5f;
    } else {
        extra = BbSettings::QuantizeUpscalerMipBias(raw);
    }
    const float total = base + extra;
    return total == 0.0f ? 0.0f : total;
}

bool TemporalUpscaler::Scaled() const {
    return scaled_session || target_width != 1920 || target_height != 1080;
}

void TemporalUpscaler::OnColorTarget(VideoCore::ImageId color) {
    if (ui_phase || !camera_motion.Depth()) {
        return;
    }
    const auto& image = texture_cache.GetImage(color);
    const auto& depth = texture_cache.GetImage(camera_motion.Depth());
    if (image.info.pixel_format == vk::Format::eR8G8B8A8Unorm &&
        image.info.size.width == depth.info.size.width &&
        image.info.size.height == depth.info.size.height) {
        ldr_target = color;
    }
}

bool TemporalUpscaler::SmaaWanted() const {
    const int aa = BbSettings::Get().aa_mode.load(std::memory_order_relaxed);
    const bool is_smaa = (aa == BbSettings::AaSmaa || aa == BbSettings::AaSmaaT2x);
    const bool is_taa_fallback = (aa == BbSettings::AaTaa && taa_size_fallback);
    return (is_smaa || is_taa_fallback) && !Active() && camera_motion.Ready();
}

bool TemporalUpscaler::SmaaT2xWanted() const noexcept {
    const int aa = BbSettings::Get().aa_mode.load(std::memory_order_relaxed);
    const bool is_t2x =
        (aa == BbSettings::AaSmaaT2x) || (aa == BbSettings::AaTaa && taa_size_fallback);
    return is_t2x &&
           BbSettings::Get().upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff &&
           !Active() && camera_motion.Ready();
}

bool TemporalUpscaler::FxaaWanted() const {
    const auto& s = BbSettings::Get();
    const int aa = s.aa_mode.load(std::memory_order_relaxed);
    return aa == BbSettings::AaFxaa && !Active() &&
           BbSettings::NativePostFxActive() && camera_motion.Ready();
}

bool TemporalUpscaler::PostLdrAaWanted() const {
    return SmaaWanted() || FxaaWanted();
}

bool TemporalUpscaler::PostLdrAaActive() const noexcept {
    return PostLdrAaWanted();
}

bool TemporalUpscaler::SharpenLdrWanted() const noexcept {
    const auto& s = BbSettings::Get();
    if (!s.sharpen.load(std::memory_order_relaxed) ||
        s.sharpness.load(std::memory_order_relaxed) <= 0.0f) {
        return false;
    }
    if (Active() || hdr_prepost_done) {
        return false;
    }
    // Under True Native HDR10 (hdr == 3) without a temporal upscaler or post-LDR AA,
    // Under True Pre-Tonemap Native HDR10 (hdr == 3), Presenter::EncodePass runs highlight-safe
    // sharpening from pre_hud_sdr_tex without touching HUD or clipping FP16 highlights (works
    // identically with AA Off and native FP16 HDR FXAA/SMAA).
    if (BbSettings::NativePostFxActive() &&
        s.hdr_swapchain_active.load(std::memory_order_relaxed) &&
        s.hdr_native.load(std::memory_order_relaxed)) {
        return false;
    }
    return camera_motion.Ready();
}

void TemporalUpscaler::ApplyPreUiPostLdr(VideoCore::ImageId color_id) {
    const bool do_aa = PostLdrAaWanted();
    const bool do_rcas = SharpenLdrWanted();
    if (!do_aa && !do_rcas) {
        return;
    }
    vk::Image smoothed{};
    if (do_aa) {
        smoothed = RunSmaa(color_id);
    }
    auto& image = texture_cache.GetImage(color_id);
    const u32 w = image.info.size.width;
    const u32 h = image.info.size.height;
    vk::Image copy_src = smoothed;
    if (do_rcas && image.info.pixel_format == vk::Format::eR8G8B8A8Unorm) {
        GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
        const bool img_storage = bool(image.usage_flags & vk::ImageUsageFlagBits::eStorage);
        if (smoothed && img_storage && smaa && smaa->OutputView()) {
            // Zero-copy fast path (FXAA/SMAA + RCAS): read RGBA8 AA output directly and write
            // sharpened RGBA8 straight back into `image` (0 RGBA32F, 0 blit, 0 copyImage).
            const vk::ImageView dst_view =
                CachedView(image, vk::Format::eR8G8B8A8Unorm, vk::ImageAspectFlagBits::eColor);
            runtime.Transit(&image, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderWrite);
            runtime.FlushBarriers();
            (void)RunLdrRcasDirect(smaa->OutputView(), dst_view, w, h);
            copy_src = vk::Image{};
        } else if (!smoothed && img_storage) {
            // Direct RGBA8 read path (AA Off + RCAS): read guest RGBA8 directly into RGBA8 scratch
            // (0 RGBA32F, 0 blitImage), then copy back into `image`.
            scheduler.EndRendering();
            const vk::ImageView src_view =
                CachedView(image, vk::Format::eR8G8B8A8Unorm, vk::ImageAspectFlagBits::eColor);
            runtime.Transit(&image, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
            runtime.FlushBarriers();
            if (const vk::Image sharpened = RunLdrRcasDirect(src_view, {}, w, h)) {
                copy_src = sharpened;
            }
        } else {
            vk::Image src_img = smoothed ? smoothed : image.GetImage();
            vk::ImageLayout src_layout = vk::ImageLayout::eGeneral;
            if (!smoothed) {
                scheduler.EndRendering();
                runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                                vk::PipelineStageFlagBits2::eBlit,
                                vk::AccessFlagBits2::eTransferRead);
                runtime.FlushBarriers();
                src_layout = vk::ImageLayout::eTransferSrcOptimal;
            }
            if (const vk::Image sharpened = RunLdrRcas(src_img, src_layout, w, h)) {
                copy_src = sharpened;
            }
        }
    }
    if (copy_src) {
        runtime.Transit(&image, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits2::eCopy,
                        vk::AccessFlagBits2::eTransferWrite);
        runtime.FlushBarriers();
        const vk::ImageCopy region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .extent = {w, h, 1},
        };
        scheduler.Record([copy_src, target = image.GetImage(), region](vk::CommandBuffer cmd) {
            cmd.copyImage(copy_src, vk::ImageLayout::eGeneral, target,
                          vk::ImageLayout::eTransferDstOptimal, region);
        });
    }
    if (native_postfx && native_postfx->HasPendingNativeHdr()) {
        runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
        native_postfx->CapturePreHudSnapshot(image.GetImage(),
                                             vk::ImageLayout::eTransferSrcOptimal, w, h,
                                             image.info.pixel_format, /*post_aa_or_rcas=*/true);
    }
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ui_ScaleformHud);
}

vk::Image TemporalUpscaler::RunSmaa(VideoCore::ImageId color_id, bool proxy) {
    auto& color = texture_cache.GetImage(color_id);
    // Gamma-space RGBA8 (luma edges want it so), sampled through its own UNORM format.
    if (color.info.pixel_format != vk::Format::eR8G8B8A8Unorm ||
        !(color.usage_flags & vk::ImageUsageFlagBits::eSampled)) {
        return {};
    }
    if (!smaa) {
        smaa = std::make_unique<Smaa>(instance, scheduler);
    }
    const bool is_fxaa = FxaaWanted();
    const int aa_now = BbSettings::Get().aa_mode.load(std::memory_order_relaxed);
    const bool temporal =
        !is_fxaa &&
        (aa_now == BbSettings::AaSmaaT2x || (aa_now == BbSettings::AaTaa && taa_size_fallback)) &&
        bool(camera_motion.Depth());
    scheduler.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
    vk::ImageView view;
    vk::ImageLayout layout = vk::ImageLayout::eGeneral;
    u32 w = color.info.size.width, h = color.info.size.height;
    vk::ImageView depth_view{};
    if (proxy) {
        VideoCore::ImageViewInfo info;
        info.format = color.info.pixel_format;
        const auto target = scene_targets.Read(color_id, info);
        view = target.view;
        layout = target.layout;
        w = scene_targets.Size().width;
        h = scene_targets.Size().height;
        if (temporal) {
            auto& depth = texture_cache.GetImage(camera_motion.Depth());
            VideoCore::ImageViewInfo di;
            di.format = depth.info.pixel_format;
            depth_view = scene_targets.Read(camera_motion.Depth(), di).view;
        }
    } else {
        view = CachedView(color, vk::Format::eR8G8B8A8Unorm, vk::ImageAspectFlagBits::eColor);
        runtime.Transit(&color, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        if (temporal) {
            auto& depth = texture_cache.GetImage(camera_motion.Depth());
            depth_view = CachedView(depth, depth.info.pixel_format, vk::ImageAspectFlagBits::eDepth);
            runtime.Transit(&depth, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
        }
        runtime.FlushBarriers();
    }
    if (is_fxaa) {
        const bool ok_sdr = smaa->RecordFxaa(view, layout, w, h);
        if (native_postfx && native_postfx->HasPendingNativeHdr()) {
            vk::ImageView nhdr_view{};
            vk::Extent2D nhdr_ext{};
            if (native_postfx->GetPendingNativeHdr(nhdr_view, nhdr_ext) &&
                smaa->RecordFxaaHdr(nhdr_view, vk::ImageLayout::eShaderReadOnlyOptimal,
                                    nhdr_ext.width, nhdr_ext.height)) {
                native_postfx->SetPendingNativeHdrAaView(smaa->HdrOutputView(), nhdr_ext);
            }
        }
        return ok_sdr ? smaa->Output() : vk::Image{};
    }
    if (temporal) {
        if (!smaa->PrepareMotion(w, h)) {
            return {};
        }
        camera_motion.RecordMotion(depth_view, smaa->MotionView(), w, h);
    }
    const bool frame_reset = reset;
    const u32 subsample_phase =
        (temporal && jitter[0] != 0.0f) ? (jitter[0] < 0.0f ? 1u : 2u) : 0u;
    if (smaa->Record(view, layout, w, h, temporal, frame_reset, subsample_phase)) {
        if (native_postfx && native_postfx->HasPendingNativeHdr()) {
            vk::ImageView nhdr_view{};
            vk::Extent2D nhdr_ext{};
            if (native_postfx->GetPendingNativeHdr(nhdr_view, nhdr_ext)) {
                const bool hdr_temporal =
                    temporal && (nhdr_ext.width == w) && (nhdr_ext.height == h);
                if (smaa->RecordHdr(nhdr_view, vk::ImageLayout::eShaderReadOnlyOptimal,
                                    nhdr_ext.width, nhdr_ext.height, hdr_temporal, frame_reset,
                                    subsample_phase,
                                    hdr_temporal ? smaa->MotionView() : vk::ImageView{})) {
                    native_postfx->SetPendingNativeHdrAaView(smaa->HdrOutputView(), nhdr_ext);
                }
            }
        }
        if (temporal) {
            reset = false;
            dispatched_last_frame = true;
        }
        return smaa->Output();
    }
    return {};
}

namespace {

/// Fullscreen post-Yebis 3D scene passes that draw onto the LDR target (`ui_color`) after
/// NativePostFX Tonemap and BEFORE Scaleform HUD begins. Frame Generation's HUDless snapshot
/// must include these so glowing lights/torches/spells are interpolated as 3D scene, not
/// treated as static HUD (which caused double images).
constexpr bool IsPostSceneNonHud(u64 ps_hash) noexcept {
    // FromSoftware post-Yebis GXGlowFilter passes (sub_e5bb70), color-paraffin filters
    // (sub_e5a010), guest FXAA/DLAA, and fullscreen post-tonemap Yebis copy / combine passes.
    return Shader::Ids::IsGlowFilterPs(ps_hash) || Shader::Ids::IsPostTonemapFilterPs(ps_hash) ||
           Shader::Ids::IsGuestAaPs(ps_hash) || Shader::Ids::IsPostTonemapCopyPs(ps_hash);
}

} // namespace

void TemporalUpscaler::OnDraw(u64 vs_hash, u64 ps_hash, VideoCore::ImageId color,
                              VideoCore::ImageId depth, bool native_viewport) {
    const bool fg_wanted = FrameGenWanted();
    // bbport (issue #67, patch by bmy): a UI draw without a color target (a Scaleform mask, color
    // writes off) writes the stencil the UI's next draws test, so it must go into the UI's
    // output-size depth like them. Left in the guest depth, the mask was lost when the next UI
    // draw switched to the UI depth (PrepareUiDepth clears its stencil): masked images (the
    // loading screen's item picture, cut out of a sheet) vanished.
    if (ui_phase && !color && depth && depth != ui_depth && ui_color) {
        const auto& depth_image = texture_cache.GetImage(depth);
        const auto& ui_target = texture_cache.GetImage(ui_color);
        const u32 dw = depth_image.info.size.width;
        const u32 dh = depth_image.info.size.height;
        const u32 uw = ui_target.info.size.width;
        const u32 uh = ui_target.info.size.height;
        if (dw + 8 > uw && uw + 8 > dw && dh + 8 > uh && uh + 8 > dh) {
            if (ui_in_place) {
                ui_depth = depth;
                return;
            }
            EnsureUiResources(ui_width, ui_height, ui_format, depth_image.info.pixel_format);
            PrepareUiDepth(depth);
            ui_depth = depth;
        }
        return;
    }
    if (ui_phase) {
        if (color && color == ui_color) {
            // Capture the HUDless frame right before the first real Scaleform UI/HUD draw (strictly
            // after NativePostFX + post-Yebis GXGlowFilter / AA passes finish drawing into ui_image).
            if (!ui_in_place && !ui_hud_started && !IsPostSceneNonHud(ps_hash)) {
                ui_hud_started = true;
                if (!hudless_taken) {
                    hudless_taken = true;
                    if (frame_generation) {
                        frame_generation->CaptureHudless(vk::Image(ui_image));
                    }
                }
            }
            // A UI movie can start without stencil and enable it for later text/masks.
            if (depth && depth != ui_depth) {
                if (ui_in_place) {
                    const auto& depth_image = texture_cache.GetImage(depth);
                    if (depth_image.info.size.width == ui_width &&
                        depth_image.info.size.height == ui_height) {
                        ui_depth = depth;
                    }
                    return;
                }
                EnsureUiResources(ui_width, ui_height, ui_format,
                                  texture_cache.GetImage(depth).info.pixel_format);
                PrepareUiDepth(depth);
                ui_depth = depth;
            }
        }
        return;
    }
    if (!Scaled() && !fg_wanted && (vs_hash == ui_trigger_vs || UiComposition::MovieShader(vs_hash))) {
        if (!smaa_done && ldr_target && (!color || color == ldr_target)) {
            ApplyPreUiPostLdr(ldr_target);
        }
        smaa_done = true;
        done_this_frame = true;
    }
    if ((!Scaled() && !fg_wanted) || !color) {
        return;
    }
    const auto& image = texture_cache.GetImage(color);
    const bool movie = vs_hash == ui_trigger_vs || UiComposition::MovieShader(vs_hash) ||
                       (scaled_session && native_viewport);
    if (ui_trace_on && ui_trace.size() < 1500) {
        ui_trace += fmt::format(" [vs {:x} {}x{} fmt {} movie {} display {}]", vs_hash,
                                image.info.size.width, image.info.size.height,
                                u32(image.info.pixel_format), movie ? 1 : 0,
                                FrameCapture::IsDisplayBuffer(image.info.guest_address) ? 1 : 0);
    }
    const bool ui_draw = movie &&
        (image.info.pixel_format == vk::Format::eR8G8B8A8Unorm ||
         image.info.pixel_format == vk::Format::eR8G8B8A8Srgb) &&
        RenderTarget(image.info.size.width, image.info.size.height) &&
        !FrameCapture::IsDisplayBuffer(image.info.guest_address);
    switch (UiComposition::Choose(Scaled() || fg_wanted, ui_draw,
                                  camera_motion.Ready() && ldr_target == color,
                                  Active() && !failed && !hdr_prepost_done)) {
    case UiComposition::Background::None:
        return;
    case UiComposition::Background::Temporal:
        RunScaled();
        if (ui_phase) {
            return;
        }
        // A failed FSR dispatch must not force UI text back to the scene resolution.
        [[fallthrough]];
    case UiComposition::Background::Copy:
        RunUiOnly(color, depth);
        return;
    }
}

void TemporalUpscaler::EnsureUiResources(u32 w, u32 h, vk::Format color, vk::Format depth) {
    // Compare against the actual allocated Vulkan image extents, not `ui_width`/`ui_height`:
    // zero-copy `ui_in_place` updates `ui_width`/`ui_height` to target size without reallocating
    // off-screen `ui_image`/`ui_depth_image`, so a live switch (e.g. 5120x2880 -> 2560x1440 or
    // 1920x1080 -> 2560x1440) could otherwise skip reallocation and either render into the top-left
    // 25% of an oversized buffer or fault the GPU (NVRM Xid 31) past the end of an undersized one.
    const UiComposition::UiResourceState state{
        .has_color_image = bool(ui_image),
        .color_extent_w = ui_image ? ui_image.image_ci.extent.width : 0u,
        .color_extent_h = ui_image ? ui_image.image_ci.extent.height : 0u,
        .color_format = static_cast<int32_t>(ui_format),
        .has_color_views = !ui_views.empty() || bool(ui_view) || bool(ui_storage_view),
        .has_depth_image = bool(ui_depth_image),
        .depth_extent_w = ui_depth_image ? ui_depth_image.image_ci.extent.width : 0u,
        .depth_extent_h = ui_depth_image ? ui_depth_image.image_ci.extent.height : 0u,
        .depth_format = static_cast<int32_t>(ui_depth_format),
        .has_depth_view = bool(ui_depth_view),
    };
    const auto decision = UiComposition::DecideUiResources(
        state, w, h, static_cast<int32_t>(color), static_cast<int32_t>(depth));
    const bool new_color = decision.recreate_color;
    const bool new_depth = decision.recreate_depth;
    if (!decision.bump_generation) {
        ui_width = w;
        ui_height = h;
        return;
    }
    if (decision.needs_sync_finish) {
        if (frame_generation) {
            frame_generation->ResetHistory();
        }
        scheduler.Finish();
    }
    ++ui_generation;
    const auto device = instance.GetDevice();
    const auto allocator = instance.GetAllocator();
    ui_width = w;
    ui_height = h;
    if (new_color) {
        ui_views.clear();
        ui_view.reset();
        ui_storage_view.reset();
        ui_image = VideoCore::HostImage(device, allocator);
        ui_image.Create(vk::ImageCreateInfo{
            .flags = vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage,
            .imageType = vk::ImageType::e2D,
            .format = color,
            .extent = {w, h, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                     vk::ImageUsageFlagBits::eTransferSrc,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        ui_format = color;
    }
    if (new_depth) {
        ui_depth_view.reset();
        ui_depth_image = VideoCore::HostImage(device, allocator);
        ui_depth_image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = depth,
            .extent = {w, h, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eDepthStencilAttachment |
                     vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const auto aspect = vk::ImageAspectFlagBits::eDepth |
            (depth == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eStencil
                                                : vk::ImageAspectFlags{});
        ui_depth_view = Check(device.createImageViewUnique({
            .image = vk::Image(ui_depth_image), .viewType = vk::ImageViewType::e2D,
            .format = depth, .subresourceRange = {aspect, 0, 1, 0, 1},
        }));
        ui_depth_format = depth;
    }
    const u32 active_rw = u32(BbSettings::Get().active_render_width.load(std::memory_order_relaxed));
    const u32 active_rh = u32(BbSettings::Get().active_render_height.load(std::memory_order_relaxed));
    std::printf("UI: native composition %ux%u (scene %ux%u), independent of FSR history\n",
                w, h, active_rw ? active_rw : render_width, active_rh ? active_rh : render_height);
}

void TemporalUpscaler::PrepareUiDepth(VideoCore::ImageId depth_id) {
    scheduler.EndRendering();
    const auto aspect = vk::ImageAspectFlagBits::eDepth |
        (ui_depth_format == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eStencil
                                                      : vk::ImageAspectFlags{});
    // Copy depth if blit is supported and explicitly requested; otherwise just clear it (UI depth test still works).
    static const bool copy_ui_depth = [] {
        const char* env = std::getenv("BB_COPY_UI_DEPTH");
        return env && env[0] == '1';
    }();
    const bool copy = copy_ui_depth && depth_id && depth_blit &&
        texture_cache.GetImage(depth_id).info.pixel_format == ui_depth_format;
    if (copy) {
        runtime.Transit(&texture_cache.GetImage(depth_id), vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
    }
    const vk::ImageSubresourceRange range{aspect, 0, 1, 0, 1};
    // Without blit support, UI depth is cleared but not copied from the scene.
    // UI elements will still depth-test correctly against the cleared buffer.
    vk::Image source{};
    vk::ImageBlit region{};
    if (copy) {
        const auto& image = texture_cache.GetImage(depth_id);
        source = vk::Image(image.backing->image);
        region = {
            .srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                vk::Offset3D{s32(image.info.size.width), s32(image.info.size.height), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                vk::Offset3D{s32(ui_width), s32(ui_height), 1}},
        };
    }
    // bbport: recorded on the recording thread (direct recording here waited for it to finish
    // everything queued, every frame).
    scheduler.Record([depth = vk::Image(ui_depth_image), range, source,
                      region](vk::CommandBuffer cmd) {
        vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = depth, .subresourceRange = range,
        };
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        cmd.clearDepthStencilImage(depth, vk::ImageLayout::eTransferDstOptimal,
                                   {.depth = 1.0f, .stencil = 0}, range);
        if (source) {
            barrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
            barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
            cmd.blitImage(source, vk::ImageLayout::eTransferSrcOptimal, depth,
                          vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eNearest);
        }
        barrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
        barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
        barrier.dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits2::eLateFragmentTests;
        barrier.dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
        barrier.newLayout = vk::ImageLayout::eGeneral;
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    });
}

void TemporalUpscaler::RunUiOnly(VideoCore::ImageId color_id, VideoCore::ImageId depth_id) {
    const auto& color = texture_cache.GetImage(color_id);
    const bool smaa_active = !hdr_prepost_done && color_id == ldr_target && PostLdrAaWanted();
    const bool sharpen_active = !hdr_prepost_done && color_id == ldr_target &&
                                color.info.pixel_format == vk::Format::eR8G8B8A8Unorm &&
                                SharpenLdrWanted();
    const int aa_now = BbSettings::Get().aa_mode.load(std::memory_order_relaxed);
    const bool smaa_temporal =
        smaa_active &&
        (aa_now == BbSettings::AaSmaaT2x || (aa_now == BbSettings::AaTaa && taa_size_fallback));
    const bool proxy_scene = camera_motion.Depth() && scene_targets.Reduced() &&
                             scene_targets.EligibleScene(color);
    const auto edges = UiComposition::ScreenEdges(target_width, target_height);
    const bool screen_only = !camera_motion.Depth() && (edges[0] < 1.0f || edges[1] < 1.0f);
    const bool fg_wanted = frame_generation && frame_generation->Wanted();
    const bool depth_matches =
        !depth_id || (texture_cache.GetImage(depth_id).info.size.width == target_width &&
                      texture_cache.GetImage(depth_id).info.size.height == target_height);

    // Zero-copy in-place UI composition when upscaler is Off (or already ran in Linear HDR before
    // NativePostFX) and the guest scene target is already at full output resolution:
    // skips ui_image/ui_depth_image allocations, PrepareUiDepth, and the redundant full-screen
    // 1:1 color blit while still scaling Scaleform's 1920x1080 viewport/scissor to output size.
    if (color.info.size.width == target_width && color.info.size.height == target_height &&
        depth_matches && !smaa_active && !proxy_scene && !screen_only && !fg_wanted) {
        if (sharpen_active) {
            ApplyPreUiPostLdr(color_id);
        } else {
            GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ui_ScaleformHud);
        }
        if (!hdr_prepost_done) {
            reset = true;
        }
        done_this_frame = ui_phase = ui_in_place = true;
        ui_width = target_width;
        ui_height = target_height;
        ui_color = color_id;
        ui_depth = depth_id;
        mt_ui_color_id.store(color_id.index, std::memory_order_relaxed);
        mt_redirected_sampled_id.store(0u, std::memory_order_relaxed);
        return;
    }

    if (auto* profiler = GpuProfiler::Get()) {
        profiler->Mark(0xF5A1'0000ull, [] { return std::string{"upscaler RunUiOnly"}; });
    }
    const auto depth_format = depth_id ? texture_cache.GetImage(depth_id).info.pixel_format
                                      : vk::Format::eD32SfloatS8Uint;
    GpuProfiler::HudMarkPass(&scheduler,
                             smaa_active ? BbStats::GpuSub_Aa_Upscaler : BbStats::GpuSub_Ui_ScaleformHud);
    EnsureUiResources(target_width, target_height, color.info.pixel_format, depth_format);
    PrepareUiDepth(depth_id);
    // Copy only the background already drawn. The subsequent menu/HUD/text draws execute
    // directly at output resolution, including frames with no scene or camera at all.
    vk::Image source = color.GetImage();
    auto source_layout = vk::ImageLayout::eTransferSrcOptimal;
    u32 source_width = color.info.size.width, source_height = color.info.size.height;
    const vk::Image smoothed = smaa_active ? RunSmaa(color_id, proxy_scene) : vk::Image{};
    const float rcas_amount =
        sharpen_active
            ? std::clamp(BbSettings::Get().sharpness.load(std::memory_order_relaxed), 0.0f, 2.0f)
            : 0.0f;
    const bool direct_rcas =
        UiComposition::CanDirectLdrRcasToUi(bool(smoothed), sharpen_active && rcas_amount > 0.0f,
                                            proxy_scene, screen_only, color.info.size.width,
                                            color.info.size.height, ui_width, ui_height,
                                            smaa && bool(smaa->OutputView()));
    if (direct_rcas) {
        // Zero-copy direct FXAA/SMAA -> RCAS into `ui_image` (0 RGBA32F scratch, 0 blits).
        const vk::ImageView ui_dst_view = EnsureUiStorageView();
        scheduler.Record([ui = vk::Image(ui_image)](vk::CommandBuffer cmd) {
            const vk::ImageMemoryBarrier2 pre_ui{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask =
                    vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = ui,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pre_ui});
        });
        (void)RunLdrRcasDirect(smaa->OutputView(), ui_dst_view, ui_width, ui_height, rcas_amount);
        scheduler.Record([ui = vk::Image(ui_image)](vk::CommandBuffer cmd) {
            const vk::ImageMemoryBarrier2 post_ui{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = ui,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &post_ui});
        });
        GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ui_ScaleformHud);
    } else {
        if (smaa_active) {
            GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ui_ScaleformHud);
        }
        if (smoothed) {
            source = smoothed;
            source_layout = vk::ImageLayout::eGeneral;
            if (proxy_scene) {
                source_width = scene_targets.Size().width;
                source_height = scene_targets.Size().height;
            }
        } else if (proxy_scene) {
            VideoCore::ImageViewInfo view;
            view.format = color.info.pixel_format;
            const auto proxy = scene_targets.Read(color_id, view,
                                                  vk::PipelineStageFlagBits2::eTransfer,
                                                  vk::AccessFlagBits2::eTransferRead);
            source = proxy.image;
            source_layout = proxy.layout;
            source_width = scene_targets.Size().width;
            source_height = scene_targets.Size().height;
        } else {
            runtime.Transit(&texture_cache.GetImage(color_id), vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
        }
        // Without a scene (the title, loading screens) on an output of another aspect ratio, the
        // frame past the game's 16:9 screen is black: the game's movies fill their whole (wider)
        // view with their background colour there, as they fill the screen at 16:9.
        const auto part = [](u32 size, float edge, bool high) {
            return s32(std::lround(float(size) * (high ? 1.0f + edge : 1.0f - edge) * 0.5f));
        };
        const float ex = screen_only ? edges[0] : 1.0f, ey = screen_only ? edges[1] : 1.0f;
        const vk::ImageBlit region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{
                vk::Offset3D{part(source_width, ex, false), part(source_height, ey, false), 0},
                vk::Offset3D{part(source_width, ex, true), part(source_height, ey, true), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{
                vk::Offset3D{part(ui_width, ex, false), part(ui_height, ey, false), 0},
                vk::Offset3D{part(ui_width, ex, true), part(ui_height, ey, true), 1}},
        };
        scheduler.Record([source, source_layout, ui = vk::Image(ui_image), region,
                          screen_only](vk::CommandBuffer cmd) {
            vk::ImageMemoryBarrier2 barrier{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask =
                    vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = ui,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
            if (screen_only) {
                const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
                const vk::ImageSubresourceRange all{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
                cmd.clearColorImage(ui, vk::ImageLayout::eTransferDstOptimal, black, all);
                const vk::MemoryBarrier2 clear_then_blit{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                };
                cmd.pipelineBarrier2(
                    {.memoryBarrierCount = 1, .pMemoryBarriers = &clear_then_blit});
            }
            cmd.blitImage(source, source_layout, ui, vk::ImageLayout::eTransferDstOptimal, region,
                          vk::Filter::eLinear);
            barrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
            barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            barrier.dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
            barrier.dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                    vk::AccessFlagBits2::eColorAttachmentWrite;
            barrier.oldLayout = vk::ImageLayout::eTransferDstOptimal;
            barrier.newLayout = vk::ImageLayout::eGeneral;
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        });
        if (sharpen_active) {
            GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
            ExtraSharpen(vk::Image(ui_image), true, ui_width, ui_height, /*full_strength=*/true);
            GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Ui_ScaleformHud);
        }
    }
    if (native_postfx && native_postfx->HasPendingNativeHdr()) {
        native_postfx->CapturePreHudSnapshot(
            vk::Image(ui_image), vk::ImageLayout::eGeneral, ui_width, ui_height, ui_format,
            /*post_aa_or_rcas=*/bool(smoothed) || sharpen_active);
    }
    if (!hdr_prepost_done && !(smaa_temporal && smoothed)) {
        reset = true; // returning to 3D must not reuse history from before a menu/loading screen
    }
    // Support Frame Generation even when Upscaler is Off or SMAA/SMAA T2x: generate camera+object
    // motion vectors from the 3D scene depth and capture the scene before Scaleform HUD draws.
    if (fg_wanted && !hdr_prepost_done) {
        if (color_id == ldr_target && camera_motion.Ready() && camera_motion.Depth()) {
            auto& cam_depth = texture_cache.GetImage(camera_motion.Depth());
            const auto cam_depth_fmt = cam_depth.info.pixel_format;
            vk::Image fg_depth_img = cam_depth.GetImage();
            vk::ImageView fg_depth_view{};
            vk::ImageLayout fg_depth_layout = vk::ImageLayout::eGeneral;
            u32 mw = cam_depth.info.size.width;
            u32 mh = cam_depth.info.size.height;
            if (proxy_scene && scene_targets.EligibleScene(cam_depth)) {
                VideoCore::ImageViewInfo di{};
                di.format = cam_depth_fmt;
                const auto dp = scene_targets.Read(camera_motion.Depth(), di);
                fg_depth_img = dp.image;
                fg_depth_view = dp.view;
                fg_depth_layout = dp.layout;
                mw = scene_targets.Size().width;
                mh = scene_targets.Size().height;
                if (fg_depth_layout != vk::ImageLayout::eGeneral) {
                    const vk::ImageAspectFlags d_asp =
                        vk::ImageAspectFlagBits::eDepth |
                        (cam_depth_fmt == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eStencil
                                                                      : vk::ImageAspectFlags{});
                    scheduler.Record([img = fg_depth_img, old_l = fg_depth_layout,
                                      d_asp](vk::CommandBuffer cmd) {
                        const vk::ImageMemoryBarrier2 b{
                            .srcStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                            vk::PipelineStageFlagBits2::eLateFragmentTests |
                                            vk::PipelineStageFlagBits2::eComputeShader,
                            .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eShaderRead,
                            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                            .oldLayout = old_l,
                            .newLayout = vk::ImageLayout::eGeneral,
                            .image = img,
                            .subresourceRange = {d_asp, 0, 1, 0, 1},
                        };
                        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
                    });
                    fg_depth_layout = vk::ImageLayout::eGeneral;
                }
            } else {
                const auto [sw, sh] = Scaled() ? SceneSize(mw, mh) : std::array<u32, 2>{mw, mh};
                mw = sw;
                mh = sh;
                fg_depth_view = CachedView(cam_depth, cam_depth_fmt, vk::ImageAspectFlagBits::eDepth);
                runtime.Transit(&cam_depth, vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eComputeShader,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
            }
            if (mw > 0 && mh > 0 && fg_depth_img && fg_depth_view) {
                EnsureFgMotionResources(mw, mh);
                scheduler.Record([m = vk::Image(fg_motion_image)](vk::CommandBuffer cmd) {
                    const vk::ImageMemoryBarrier2 pre{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eNone,
                        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                        .oldLayout = vk::ImageLayout::eUndefined,
                        .newLayout = vk::ImageLayout::eGeneral,
                        .image = m,
                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                    };
                    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pre});
                });
                camera_motion.RecordMotion(fg_depth_view, *fg_motion_view, mw, mh);
                scheduler.Record([m = vk::Image(fg_motion_image)](vk::CommandBuffer cmd) {
                    const vk::ImageMemoryBarrier2 post{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                        .oldLayout = vk::ImageLayout::eGeneral,
                        .newLayout = vk::ImageLayout::eGeneral,
                        .image = m,
                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                    };
                    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &post});
                });
                const auto now = std::chrono::steady_clock::now();
                float frame_ms = std::chrono::duration<float, std::milli>(now - last_frame).count();
                if (frame_ms <= 0.0f || frame_ms > 200.0f) {
                    frame_ms = 16.6f;
                }
                last_frame = now;
                CaptureFrameGenScene(fg_depth_img, cam_depth_fmt, fg_depth_layout,
                                     vk::Image(fg_motion_image), *fg_motion_view, mw, mh, ui_width,
                                     ui_height, frame_ms, reset);
            }
        } else {
            frame_generation->ResetHistory();
        }
    }
    done_this_frame = ui_phase = true;
    ui_in_place = false;
    ui_hud_started = true;
    hudless_taken = false;
    ui_color = color_id;
    ui_depth = depth_id;
    mt_ui_color_id.store(color_id.index, std::memory_order_relaxed);
    mt_redirected_sampled_id.store(color_id.index, std::memory_order_relaxed);
}

void TemporalUpscaler::EnsureFgMotionResources(u32 w, u32 h) {
    if (fg_motion_image && fg_motion_view && fg_motion_w == w && fg_motion_h == h) {
        return;
    }
    scheduler.Finish();
    const auto device = instance.GetDevice();
    fg_motion_view.reset();
    fg_motion_image = VideoCore::HostImage(device, instance.GetAllocator());
    fg_motion_image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16Sfloat,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    fg_motion_view = Check(device.createImageViewUnique({
        .image = vk::Image(fg_motion_image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    fg_motion_w = w;
    fg_motion_h = h;
}

void TemporalUpscaler::EnsureLiveInputResources(u32 w, u32 h, vk::Format color_fmt,
                                                vk::Format depth_fmt) {
    if (live_color_image && live_depth_image && live_input_w == w && live_input_h == h &&
        live_color_fmt == color_fmt && live_depth_fmt == depth_fmt) {
        return;
    }
    scheduler.Finish();
    const auto device = instance.GetDevice();
    const auto allocator = instance.GetAllocator();
    live_input_w = w;
    live_input_h = h;
    live_color_fmt = color_fmt;
    live_depth_fmt = depth_fmt;
    live_color_view.reset();
    live_depth_view.reset();
    live_color_image = VideoCore::HostImage(device, allocator);
    live_color_image.Create(vk::ImageCreateInfo{
        .flags = vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage,
        .imageType = vk::ImageType::e2D,
        .format = color_fmt,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    live_color_view = Check(device.createImageViewUnique({
        .image = vk::Image(live_color_image),
        .viewType = vk::ImageViewType::e2D,
        .format = color_fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    live_depth_image = VideoCore::HostImage(device, allocator);
    live_depth_image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = depth_fmt,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc |
                 vk::ImageUsageFlagBits::eDepthStencilAttachment,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    live_depth_view = Check(device.createImageViewUnique({
        .image = vk::Image(live_depth_image),
        .viewType = vk::ImageViewType::e2D,
        .format = depth_fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1},
    }));
    std::printf("Upscaler: live preset input %ux%u (resampled from guest scene)\n", w, h);
}

void TemporalUpscaler::RunScaled() {
    if (applied_upscaler != BbSettings::EffectiveUpscaler() ||
        applied_preset != BbSettings::RenderPreset()) {
        return;
    }
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
    if (auto* profiler = GpuProfiler::Get()) {
        const auto eff = BbSettings::EffectiveUpscaler();
        const char* label =
            eff == BbSettings::UpscalerDlss     ? "upscaler RunScaled (DLSS/DLAA)"
            : eff == BbSettings::UpscalerFsr411 ? "upscaler RunScaled (FSR 4.1.1)"
            : eff == BbSettings::UpscalerFsr4   ? "upscaler RunScaled (FSR 4)"
            : eff == BbSettings::UpscalerTaa    ? "upscaler RunScaled (TAA/SMAA)"
                                                : "upscaler RunScaled (FSR 3.1)";
        profiler->Mark(0xF5A0'0000ull ^ std::hash<std::string_view>{}(label),
                       [label] { return std::string{label}; });
    }
    auto& color = texture_cache.GetImage(ldr_target);
    auto& depth = texture_cache.GetImage(camera_motion.Depth());
    // The scene fills the top-left guest_w x guest_h of its targets (iw x ih, aligned by the game).
    const u32 iw = color.info.size.width, ih = color.info.size.height;
    const auto [guest_w, guest_h] = SceneSize(iw, ih);
    const u32 ow = target_width, oh = target_height;
    if (depth.info.size.width != iw || depth.info.size.height != ih) {
        return;
    }
    const bool reduced_proxy = scene_targets.Reduced() &&
                               scene_targets.EligibleScene(color) &&
                               scene_targets.EligibleScene(depth);
    u32 w = guest_w, h = guest_h;
    if (reduced_proxy) {
        w = scene_targets.Size().width;
        h = scene_targets.Size().height;
    } else if (scaled_session && depth_blit) {
        const auto req = SceneResolution::ForPreset(applied_preset, {ow, oh});
        if (req.width > 0 && req.height > 0 && req.width <= guest_w && req.height <= guest_h) {
            w = req.width;
            h = req.height;
        }
    }
    if (w > ow || h > oh) {
        return;
    }
    if (!EnsureResources(w, h, ow, oh, false)) {
        failed = true;
        return;
    }
    EnsureUiResources(ow, oh, color.info.pixel_format, depth.info.pixel_format);
    PrepareUiDepth(camera_motion.Depth());
    const auto depth_format = depth.info.pixel_format;
    // Views kept across frames: FSR 4 registers images by view in a registry of eight.
    vk::Image depth_image = depth.GetImage(), color_image = color.GetImage();
    vk::ImageView depth_view{}, color_view{};
    vk::ImageLayout depth_layout = vk::ImageLayout::eGeneral;
    u32 source_width = iw, source_height = ih;
    if (!scaled_session || reduced_proxy) {
        VideoCore::ImageViewInfo ci, di;
        ci.format = color.info.pixel_format;
        di.format = depth_format;
        const auto cp = scene_targets.Read(ldr_target, ci);
        const auto dp = scene_targets.Read(camera_motion.Depth(), di);
        color_image = cp.image;
        color_view = cp.view;
        depth_image = dp.image;
        depth_view = dp.view;
        depth_layout = dp.layout;
        source_width = w;
        source_height = h;
    } else if (w != guest_w || h != guest_h) {
        EnsureLiveInputResources(w, h, color.info.pixel_format, depth_format);
        scheduler.EndRendering();
        runtime.Transit(&depth, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        runtime.Transit(&color, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
        const vk::Image src_c = color.GetImage();
        const vk::Image src_d = depth.GetImage();
        const vk::Image dst_c = vk::Image(live_color_image);
        const vk::Image dst_d = vk::Image(live_depth_image);
        const auto d_aspect = vk::ImageAspectFlagBits::eDepth |
            (depth_format == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eStencil
                                                          : vk::ImageAspectFlags{});
        const vk::ImageBlit blit_c{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(guest_w), s32(guest_h), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        const vk::ImageBlit blit_d{
            .srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(guest_w), s32(guest_h), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        scheduler.Record([src_c, src_d, dst_c, dst_d, d_aspect, blit_c, blit_d](vk::CommandBuffer cmd) {
            std::array<vk::ImageMemoryBarrier2, 2> pre{{
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .image = dst_c,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .image = dst_d,
                    .subresourceRange = {d_aspect, 0, 1, 0, 1},
                },
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = pre.data()});
            cmd.blitImage(src_c, vk::ImageLayout::eTransferSrcOptimal, dst_c,
                          vk::ImageLayout::eTransferDstOptimal, blit_c, vk::Filter::eLinear);
            cmd.blitImage(src_d, vk::ImageLayout::eTransferSrcOptimal, dst_d,
                          vk::ImageLayout::eTransferDstOptimal, blit_d, vk::Filter::eNearest);
            std::array<vk::ImageMemoryBarrier2, 2> post{{
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .image = dst_c,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .image = dst_d,
                    .subresourceRange = {d_aspect, 0, 1, 0, 1},
                },
            }};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = post.data()});
        });
        color_image = dst_c;
        color_view = *live_color_view;
        depth_image = dst_d;
        depth_view = *live_depth_view;
        source_width = w;
        source_height = h;
    } else {
        depth_view = CachedView(depth, depth_format, vk::ImageAspectFlagBits::eDepth);
        color_view = CachedView(color, color.info.pixel_format, vk::ImageAspectFlagBits::eColor);
        runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    // bbport: the motion pass and FSR 3 are recorded through the scheduler, on a recording
    // thread (recording them here cost the draw recording thread ~5% of its time, plus a wait
    // for the recording thread every frame). FSR 4 and TAA keep their frame bookkeeping on
    // this thread and record directly below.
    const auto barrier = [&](vk::Image image, vk::ImageAspectFlags aspect,
                             vk::ImageLayout old_layout, vk::PipelineStageFlags2 src_stage,
                             vk::AccessFlags2 src_access, vk::ImageLayout new_layout,
                             vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = old_layout,
            .newLayout = new_layout,
            .image = image,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
        scheduler.Record([b](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
        });
    };
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto color_access = vk::AccessFlagBits2::eColorAttachmentRead |
                              vk::AccessFlagBits2::eColorAttachmentWrite;
    const auto rw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    // The previous frame's display pass read it: all commands before.
    barrier(vk::Image(ui_image), vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
            all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral, all, rw);
    barrier(vk::Image(motion_image), vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eUndefined,
            all, vk::AccessFlagBits2::eNone, vk::ImageLayout::eGeneral,
            vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite);
    camera_motion.RecordMotion(depth_view, *motion_view, w, h);
    barrier(vk::Image(motion_image), vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral,
            vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite,
            vk::ImageLayout::eGeneral, all, vk::AccessFlagBits2::eShaderRead);

    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - last_frame).count();
    if (frame_ms <= 0.0f || frame_ms > 200.0f) {
        frame_ms = 16.6f;
    }
    last_frame = now;
    const bool frame_reset = reset; // the branches below clear it

    // bbport: FSR 4 writes its HDR-format output, copied into the output-size UI image.
    if (UseFsr4() || UseDlss() || BbSettings::EffectiveUpscaler() == BbSettings::UpscalerTaa) {
        const auto cmdbuf = scheduler.CommandBuffer(); // after the commands recorded above
        barrier(vk::Image(output_image), vk::ImageAspectFlagBits::eColor,
                vk::ImageLayout::eUndefined, all, vk::AccessFlagBits2::eNone,
                vk::ImageLayout::eGeneral, all, rw);
        bool ok4 = true;
        if (BbSettings::EffectiveUpscaler() == BbSettings::UpscalerTaa) {
            RecordTaa(cmdbuf, color_view, depth_view, ReactiveOn() && mask_ready);
        } else if (UseDlss()) {
            fsr4_linear_frame = false;
            ok4 = RecordDlss(cmdbuf,
                             {color_image, color_view, color.info.pixel_format,
                              vk::ImageAspectFlagBits::eColor, source_width, source_height},
                             {depth_image, depth_view, depth_format, vk::ImageAspectFlagBits::eDepth,
                              source_width, source_height},
                             w, h, ow, oh, frame_ms, false);
        } else {
            // bbport: FSR 4 treats its colour as linear light; this frame is the game's
            // tonemapped, sRGB-encoded one. Decoded first, the output encoded again below.
            // BB_FSR4_LINEAR=0 or toggle bit 63: the encoded frame as before (A/B).
            static const bool linear_env = [] {
                const char* env = std::getenv("BB_FSR4_LINEAR");
                return !env || env[0] != '0';
            }();
            // An sRGB-format frame is decoded by its view already (and encoded by the blit).
            const bool srgb_format = [](vk::Format fmt) noexcept -> bool {
                switch (fmt) {
                case vk::Format::eR8Srgb:
                case vk::Format::eR8G8Srgb:
                case vk::Format::eR8G8B8Srgb:
                case vk::Format::eB8G8R8Srgb:
                case vk::Format::eR8G8B8A8Srgb:
                case vk::Format::eB8G8R8A8Srgb:
                case vk::Format::eA8B8G8R8SrgbPack32:
                case vk::Format::eBc1RgbSrgbBlock:
                case vk::Format::eBc1RgbaSrgbBlock:
                case vk::Format::eBc2SrgbBlock:
                case vk::Format::eBc3SrgbBlock:
                case vk::Format::eBc7SrgbBlock:
                    return true;
                default:
                    return false;
                }
            }(color.info.pixel_format);
            fsr4_linear_frame = linear_env && fsr4_linear_image && !srgb_format &&
                                !BbToggle::Disabled(BbToggle::Fsr4EncodedInput);
            Fsr4Upscaler::Image input{color_image, color_view, source_width, source_height};
            {
                static int reported = -1;
                if (int(fsr4_linear_frame) != reported) {
                    reported = int(fsr4_linear_frame);
                    std::printf("Upscaler: FSR 4 input %s (%s)\n",
                                fsr4_linear_frame ? "decoded to linear light" : "as it is",
                                vk::to_string(color.info.pixel_format).c_str());
                }
            }
            if (fsr4_linear_frame) {
                const vk::ImageMemoryBarrier2 to_write{
                    .srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eNone,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(fsr4_linear_image),
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
                const vk::MemoryBarrier2 source_ready{
                    .srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead};
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &source_ready,
                                         .imageMemoryBarrierCount = 1,
                                         .pImageMemoryBarriers = &to_write});
                const vk::DescriptorImageInfo src{.imageView = color_view,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
                const vk::DescriptorImageInfo dst{.imageView = *fsr4_linear_view,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
                const std::array<vk::WriteDescriptorSet, 2> writes{{
                    {.dstBinding = 0, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &src},
                    {.dstBinding = 1, .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &dst},
                }};
                const u32 unused = 0;
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fsr4_decode_pipeline);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                            *fsr4_decode_pipeline_layout, 0, writes);
                cmdbuf.pushConstants(*fsr4_decode_pipeline_layout,
                                     vk::ShaderStageFlagBits::eCompute, 0, sizeof(unused), &unused);
                cmdbuf.dispatch((source_width + 7) / 8, (source_height + 7) / 8, 1);
                const vk::MemoryBarrier2 decoded{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = all,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead};
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &decoded});
                input = {vk::Image(fsr4_linear_image), *fsr4_linear_view, source_width,
                         source_height};
            }
            ok4 = RecordFsr4(cmdbuf, input,
                            {depth_image, depth_view, source_width, source_height, depth_format},
                            w, h, ow, oh, frame_ms);
            if (ok4 && fsr4_linear_frame) {
                const vk::MemoryBarrier2 upscaled{
                    .srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                     vk::AccessFlagBits2::eShaderStorageWrite};
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &upscaled});
                const vk::DescriptorImageInfo out{.imageView = *output_view,
                                                  .imageLayout = vk::ImageLayout::eGeneral};
                const vk::WriteDescriptorSet write{.dstBinding = 0, .descriptorCount = 1,
                    .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &out};
                const u32 unused = 0;
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *fsr4_encode_pipeline);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
                                            *fsr4_encode_pipeline_layout, 0, write);
                cmdbuf.pushConstants(*fsr4_encode_pipeline_layout,
                                     vk::ShaderStageFlagBits::eCompute, 0, sizeof(unused), &unused);
                cmdbuf.dispatch((ow + 7) / 8, (oh + 7) / 8, 1);
                const vk::MemoryBarrier2 encoded{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eBlit,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eTransferRead};
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &encoded});
            }
            // The game's (encoded) frame, as the output is encoded again by now.
            if (ok4 && mask_ready) {
                RecordFsr4Reactive(cmdbuf, color_view, w, h, ow, oh);
            }
        }
        if (ok4) {
            if (BbSettings::EffectiveUpscaler() != BbSettings::UpscalerTaa) {
                ExtraSharpen(vk::Image(output_image), false, ow, oh);
            }
            RecordDebugOverlay(vk::Image(output_image), false, ow, oh, ReactiveOn() && mask_ready);
            // S6-5: Narrow output_image -> ui_image blit barriers from eAllCommands / full-L2
            // flush to exact compute/color-attachment -> blit stage & access masks.
            barrier(vk::Image(output_image), vk::ImageAspectFlagBits::eColor,
                    vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral,
                    vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferRead);
            barrier(vk::Image(ui_image), vk::ImageAspectFlagBits::eColor,
                    vk::ImageLayout::eGeneral,
                    vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                        vk::PipelineStageFlagBits2::eFragmentShader |
                        vk::PipelineStageFlagBits2::eComputeShader |
                        vk::PipelineStageFlagBits2::eBlit,
                    vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eShaderRead |
                        vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
                    vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eBlit,
                    vk::AccessFlagBits2::eTransferWrite);
            const vk::ImageBlit region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                         vk::Offset3D{s32(ow), s32(oh), 1}},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstOffsets = std::array{vk::Offset3D{0, 0, 0},
                                         vk::Offset3D{s32(ow), s32(oh), 1}},
            };
            cmdbuf.blitImage(vk::Image(output_image), vk::ImageLayout::eGeneral,
                             vk::Image(ui_image), vk::ImageLayout::eGeneral, region,
                             vk::Filter::eNearest);
            barrier(vk::Image(ui_image), vk::ImageAspectFlagBits::eColor,
                    vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eBlit,
                    vk::AccessFlagBits2::eTransferWrite, vk::ImageLayout::eGeneral,
                    vk::PipelineStageFlagBits2::eColorAttachmentOutput, color_access);
            reset = false;
            dispatched_last_frame = true;
            if (const int dump = DumpFrame(); dump >= 0) {
                camera_motion.PrintState(dump);
                DumpImages(instance, scheduler, cmdbuf, dump,
                           {{color_image, source_width, source_height, 4, "input", "rgba"},
                            {vk::Image(motion_image), w, h, 4, "motion", "rg16f"},
                            {vk::Image(output_image), ow, oh, 8, "output", "rgba16f"}});
                DumpImages(instance, scheduler, cmdbuf, dump,
                           {{depth_image, source_width, source_height, 4, "depth", "f32",
                             vk::ImageAspectFlagBits::eDepth}});
                if (BbSettings::EffectiveUpscaler() == BbSettings::UpscalerTaa &&
                    std::getenv("BB_TAA_DIAGNOSTICS")) {
                    DumpImages(instance, scheduler, cmdbuf, dump,
                               {{vk::Image(taa_history[taa_next]),ow,oh,16,
                                 "previous_history","rgba32f"},
                                {vk::Image(opaque_image),ow,oh,8,"history_sample","rgba16f"}});
                }
                // ObjectMotion's attachment can be in a different resolution from the FSR
                // inputs: only dump it when it matches, to avoid an out-of-bounds GPU copy.
                if (const auto object = camera_motion.ObjectMotionImage(w, h); object) {
                    DumpImages(instance, scheduler, cmdbuf, dump,
                               {{object, w, h, 8, "objects", "rg32ui"}});
                }
            }
        }
        if (ok4) {
            if (native_postfx && native_postfx->HasPendingNativeHdr()) {
                native_postfx->CapturePreHudSnapshot(vk::Image(ui_image), vk::ImageLayout::eGeneral,
                                                     ow, oh, ui_format, /*post_aa_or_rcas=*/true);
            }
            CaptureFrameGenScene(depth_image, depth_format, depth_layout, vk::Image(motion_image),
                                 *motion_view, w, h, ow, oh, frame_ms, frame_reset);
        }
        done_this_frame = true;
        if (ok4) {
            ui_phase = true;
            ui_in_place = false;
            ui_hud_started = true;
            hudless_taken = false;
            ui_color = ldr_target;
            ui_depth = camera_motion.Depth();
            mt_ui_color_id.store(ldr_target.index, std::memory_order_relaxed);
            mt_redirected_sampled_id.store(ldr_target.index, std::memory_order_relaxed);
        }
        return;
    }

    const auto& settings = BbSettings::Get();
    FfxVkPortableUpscaleDispatchInfo info{};
    info.structSize = sizeof(info);
    info.color = Describe(color_image, color.info.pixel_format, source_width, source_height,
                          color.usage_flags, vk::ImageAspectFlagBits::eColor,
                          FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.depth = Describe(depth_image, depth_format, source_width, source_height, depth.usage_flags,
                          vk::ImageAspectFlagBits::eDepth,
                          FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.motionVectors = Describe(vk::Image(motion_image), vk::Format::eR16G16Sfloat, w, h,
                                  vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                                  vk::ImageAspectFlagBits::eColor,
                                  FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.output = Describe(vk::Image(ui_image), vk::Format::eR8G8B8A8Unorm, ow, oh,
                           vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                               vk::ImageUsageFlagBits::eColorAttachment,
                           vk::ImageAspectFlagBits::eColor,
                           FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    info.exposure.structSize = sizeof(info.exposure);
    info.reactiveMask.structSize = sizeof(info.reactiveMask);
    if (mask_ready && ReactiveOn()) {
        info.reactiveMask = Describe(vk::Image(reactive_image), vk::Format::eR8Unorm, w, h,
            vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
            vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    }

    info.transparencyAndCompositionMask.structSize = sizeof(info.transparencyAndCompositionMask);
    const float sign = BbToggle::Disabled(1u << 26) ? -1.0f : 1.0f;
    info.jitterOffset = {sign * jitter[0], sign * jitter[1]};
    info.motionVectorScale = {1.0f, 1.0f};
    info.renderSize = {w, h};
    info.outputSize = {ow, oh};
    info.frameTimeMilliseconds = frame_ms;
    info.preExposure = 1.0f;
    info.cameraNear = camera_motion.Near();
    info.cameraFar = 3000.0f;
    info.cameraVerticalFovRadians = camera_motion.VerticalFov();
    info.viewSpaceToMeters = 1.0f;
    info.sharpness = std::min(settings.sharpness.load(), 1.0f);
    info.enableSharpening = settings.sharpen ? VK_TRUE : VK_FALSE;
    info.reset = reset ? VK_TRUE : VK_FALSE;
    info.frameId = frame_id++;

    FfxVkPortableUpscaleCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    create_info.maxRenderSize = {w, h};
    create_info.maxOutputSize = {ow, oh};
    // The command buffer is the recording thread's, known when the dispatch is recorded: the
    // check sees a placeholder.
    auto checked = info;
    checked.commandBuffer = reinterpret_cast<VkCommandBuffer>(uintptr_t{1});
    bool ok = false;
    if (const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&create_info, &checked)) {
        PrintIssues("scaled dispatch", issues);
        failed = true;
    } else {
        // The context is only used here and destroyed after scheduler.Finish(); a dispatch
        // that fails sets `failed` at the next frame (the UI then draws over this one).
        scheduler.Record([this, ctx = context, info](vk::CommandBuffer cmdbuf) mutable {
            info.commandBuffer = cmdbuf;
            if (ffxVkPortableUpscaleContextRecordDispatch(ctx, &info) != FFX_VK_PORTABLE_OK) {
                std::printf("Upscaler: FSR 3 scaled dispatch failed\n");
                dispatch_failed.store(true, std::memory_order_relaxed);
            }
        });
        ok = true;
        reset = false;
        dispatched_last_frame = true;
        ExtraSharpen(vk::Image(ui_image), true, ow, oh);
        RecordDebugOverlay(vk::Image(ui_image), true, ow, oh, ReactiveOn() && mask_ready);
    }
    barrier(vk::Image(ui_image), vk::ImageAspectFlagBits::eColor, vk::ImageLayout::eGeneral, all,
            rw, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            color_access);

    if (ok) {
        if (native_postfx && native_postfx->HasPendingNativeHdr()) {
            native_postfx->CapturePreHudSnapshot(vk::Image(ui_image), vk::ImageLayout::eGeneral, ow,
                                                 oh, ui_format, /*post_aa_or_rcas=*/true);
        }
        CaptureFrameGenScene(depth_image, depth_format, depth_layout, vk::Image(motion_image),
                             *motion_view, w, h, ow, oh, frame_ms, frame_reset);
    }
    done_this_frame = true; // the UI is not jittered
    scheduler.BumpDescriptorStateEpoch();
    if (ok) {
        ui_phase = true;
        ui_in_place = false;
        ui_hud_started = true;
        hudless_taken = false;
        ui_color = ldr_target;
        ui_depth = camera_motion.Depth();
        mt_ui_color_id.store(ldr_target.index, std::memory_order_relaxed);
        mt_redirected_sampled_id.store(ldr_target.index, std::memory_order_relaxed);
    }
}

vk::ImageView TemporalUpscaler::Mirror(vk::Image image, std::vector<MirrorView>& views,
                                       vk::Format format, vk::ComponentMapping mapping,
                                       bool sampled_only) {
    // Self-validate against image recreation: never return a view belonging to a previous image.
    if (!views.empty() && views.front().image != image) {
        views.clear();
    }
    for (const auto& entry : views) {
        if (entry.image == image && entry.format == format && entry.mapping == mapping &&
            entry.sampled_only == sampled_only) {
            return *entry.view;
        }
    }
    const vk::ImageViewUsageCreateInfo usage{
        .usage = sampled_only
                     ? vk::ImageUsageFlags{vk::ImageUsageFlagBits::eSampled}
                     : (vk::ImageUsageFlagBits::eSampled |
                        vk::ImageUsageFlagBits::eColorAttachment),
    };
    auto view = Check(instance.GetDevice().createImageViewUnique({
        .pNext = &usage,
        .image = image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .components = mapping,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    const vk::ImageView handle = *view;
    views.push_back({image, format, mapping, sampled_only, std::move(view)});
    return handle;
}

bool TemporalUpscaler::RedirectColor(VideoCore::ImageId color,
                                     const VideoCore::ImageViewInfo& view_info, Target& target) {
    if (ui_phase && color == ui_color) {
        if (ui_in_place) {
            target = {vk::ImageView{}, vk::ImageLayout::eUndefined, ui_width, ui_height, true};
            return true;
        }
        // Fallback capture if OnDraw did not already capture HUDless before the first UI draw
        // (e.g. RunUiOnly / RunScaled triggered directly by the first Scaleform draw).
        if (ui_hud_started && !hudless_taken) {
            hudless_taken = true;
            if (frame_generation) {
                frame_generation->CaptureHudless(vk::Image(ui_image));
            }
        }
        // If a post-Yebis pass previously sampled ui_image during ui_phase, complete shader reads
        // before binding ui_image as a color target again (WAR hazard) and force a fresh write->read
        // barrier before the next RedirectSampled (including the final Display pass).
        if (ui_read_barrier) {
            ui_read_barrier = false;
            scheduler.EndRendering();
            const vk::ImageMemoryBarrier2 war{
                .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = vk::Image(ui_image),
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            scheduler.Record([war](vk::CommandBuffer cmd) {
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &war});
            });
        }
        target = {Mirror(vk::Image(ui_image), ui_views, view_info.format, {}),
                  vk::ImageLayout::eGeneral, ui_width, ui_height, true};
        return true;
    }
    const auto& image = texture_cache.GetImage(color);
    const VAddr address = image.info.guest_address;
    if (!FrameCapture::IsDisplayBuffer(address)) {
        display_redirect = false;
        mt_redirected_sampled_id.store((ui_phase && !ui_in_place) ? ui_color.index : 0u,
                                       std::memory_order_relaxed);
        return false;
    }
    std::scoped_lock lock{display_mutex};
    auto& display = displays[address];
    if (!display_redirect) {
        display.valid = false; // not upscaled: the presenter shows the guest buffer
        return false;
    }
    if (!display.image || display.format != image.info.pixel_format ||
        display.ui_generation != ui_generation ||
        display.image.image_ci.extent.width != ui_width ||
        display.image.image_ci.extent.height != ui_height) {
        const auto device = instance.GetDevice();
        scheduler.Finish();
        display.views.clear();
        std::printf("Display: host buffer %ux%u (live)\n", ui_width, ui_height);
        display.format = image.info.pixel_format;
        display.width = ui_width;
        display.height = ui_height;
        display.ui_generation = ui_generation;
        display.image = VideoCore::HostImage(device, instance.GetAllocator());
        display.image.Create(vk::ImageCreateInfo{
            .flags = vk::ImageCreateFlagBits::eMutableFormat,
            .imageType = vk::ImageType::e2D,
            .format = display.format,
            .extent = {ui_width, ui_height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        display.views.clear();
    }
    scheduler.EndRendering();
    const vk::ImageMemoryBarrier2 b{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        // The guest render pass uses LOAD, even for a full-screen display copy.
        // Its attachment load must wait for this layout transition as well.
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                         vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = vk::Image(display.image),
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    scheduler.Record([b](vk::CommandBuffer cmd) {
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    });
    display.valid = true;
    target = {Mirror(vk::Image(display.image), display.views, view_info.format, {}),
              vk::ImageLayout::eGeneral, ui_width, ui_height};
    return true;
}

bool TemporalUpscaler::RedirectDepth(VideoCore::ImageId depth, Target& target) {
    if (!ui_phase || depth != ui_depth) {
        return false;
    }
    if (ui_in_place) {
        target = {vk::ImageView{}, vk::ImageLayout::eUndefined, ui_width, ui_height, true};
        return true;
    }
    target = {*ui_depth_view, vk::ImageLayout::eGeneral, ui_width, ui_height, true};
    return true;
}

bool TemporalUpscaler::IsUiColorAddress(VAddr address) const {
    return ui_color && texture_cache.GetImage(ui_color).info.guest_address == address;
}

bool TemporalUpscaler::RedirectSampled(VideoCore::ImageId image,
                                       const VideoCore::ImageViewInfo& info, vk::ImageView& view,
                                       vk::ImageLayout& layout) {
    if (!RedirectsSampled(image)) {
        return false;
    }
    if (!ui_read_barrier) {
        ui_read_barrier = true;
        scheduler.EndRendering();
        const vk::ImageMemoryBarrier2 b{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = vk::Image(ui_image),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        scheduler.Record([b](vk::CommandBuffer cmd) {
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
        });
    }
    if (display_redirect) {
        last_sampled_format = info.format;
        last_sampled_mapping = info.mapping;
        has_last_sampled_view = true;
    }
    view = Mirror(vk::Image(ui_image), ui_views, info.format, info.mapping);
    layout = vk::ImageLayout::eGeneral;
    return true;
}

void TemporalUpscaler::CaptureFrameGenScene(vk::Image depth_image, vk::Format depth_format,
                                            vk::ImageLayout depth_layout, vk::Image motion_img,
                                            vk::ImageView motion_v, u32 w, u32 h, u32 ow, u32 oh,
                                            float frame_ms, bool frame_reset) {
    if (!frame_generation || !frame_generation->Wanted()) {
        return;
    }
    const float sign = BbToggle::Disabled(1u << 26) ? -1.0f : 1.0f;
    FrameGeneration::Scene scene{
        .color = vk::Image(ui_image),
        .color_view = Mirror(vk::Image(ui_image), ui_views, ui_format, {}),
        .color_format = ui_format,
        .width = ow,
        .height = oh,
        .depth = depth_image,
        .depth_format = depth_format,
        .depth_layout = depth_layout,
        .motion = motion_img,
        .motion_view = motion_v,
        .render_width = w,
        .render_height = h,
        .jitter_x = sign * jitter[0],
        .jitter_y = sign * jitter[1],
        .frame_ms = frame_ms,
        .camera_near = camera_motion.Near(),
        .camera_far = 3000.0f,
        .vertical_fov = camera_motion.VerticalFov(),
        .reset = frame_reset,
        .hdr = (ui_format == vk::Format::eR16G16B16A16Sfloat) ||
               (BbSettings::Get().hdr_output.load(std::memory_order_relaxed) &&
                ui_format == vk::Format::eA2B10G10R10UnormPack32),
        .camera_position = {},
        .camera_up = {},
        .camera_right = {},
        .camera_forward = {},
        .dlssg_matrices = {},
    };
    camera_motion.CameraVectors(scene.camera_position, scene.camera_up, scene.camera_right,
                                scene.camera_forward);
    (void)camera_motion.ComputeDlssgMatrices(scene.dlssg_matrices);
    frame_generation->CaptureScene(scene);
}

void TemporalUpscaler::OnDisplayPassStart(VAddr address) {
    // Periodically clean up stale proxy render targets to prevent VRAM leak during level transitions.
    static u64 last_cleanup_frame = 0;
    const u64 current_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    if (current_frame - last_cleanup_frame >= 60) { // ~1 second at 60 FPS
        scene_targets.CleanupStaleEntries();
        last_cleanup_frame = current_frame;
    }
    // Cinematics can finish the LDR scene without drawing a Scaleform movie/HUD. The camera
    // already uses the output's aspect, so presenting the native 16:9 buffer would squeeze it.
    // Finish that scene at the display-copy boundary, while its camera and depth still exist.
    // The display pass then reads the same output-size image as frames which have UI.
    static const bool finish_without_ui = [] {
        const char* value = std::getenv("BB_SCENE_WITHOUT_UI");
        return !(value && value[0] == '0');
    }();
    if (finish_without_ui && (Scaled() || FrameGenWanted()) && !ui_phase && ldr_target &&
        camera_motion.Ready()) {
        if (Active() && !failed && !hdr_prepost_done) {
            RunScaled();
        }
        if (!ui_phase) {
            RunUiOnly(ldr_target, camera_motion.Depth());
            ui_hud_started = false;
        }
        if (ui_phase) {
            static u64 count = 0;
            if (++count <= 3 || (count & (count - 1)) == 0) {
                std::printf("Scene output: frame without UI completed at %ux%u (%llu so far)\n",
                            ui_width, ui_height, static_cast<unsigned long long>(count));
            }
        }
    } else if (finish_without_ui && !Scaled() && !FrameGenWanted() && !smaa_done && ldr_target &&
               (PostLdrAaWanted() || SharpenLdrWanted())) {
        ApplyPreUiPostLdr(ldr_target);
        smaa_done = true;
        done_this_frame = true;
    }
    if (frame_generation) {
        if (ui_phase && !ui_in_place && ui_image && frame_generation->Wanted()) {
            frame_generation->Interpolate(vk::Image(ui_image), address);
        } else {
            frame_generation->ResetHistory();
        }
    }
}

bool TemporalUpscaler::FrameGenWanted() const noexcept {
    return frame_generation && frame_generation->Wanted();
}

void TemporalUpscaler::SetNativeObjectVelocity(vk::ImageView view, vk::ImageLayout layout,
                                               u32 fps_q4_int) noexcept {
    camera_motion.SetNativeVelocity(view, layout, fps_q4_int);
}

bool TemporalUpscaler::DisplayOverride(VAddr address, Display& display,
                                       vk::Format view_format,
                                       vk::ComponentMapping view_mapping) {
    std::scoped_lock lock{display_mutex};
    const auto it = displays.find(address);
    if (it == displays.end() || !it->second.valid || !it->second.image ||
        it->second.ui_generation != ui_generation) {
        return false;
    }
    const auto& ext = it->second.image.image_ci.extent;
    const vk::Image img = vk::Image(it->second.image);
    vk::ImageView sv{};
    if (view_format != vk::Format::eUndefined) {
        sv = Mirror(img, it->second.views, view_format, view_mapping, /*sampled_only=*/true);
    }
    display = {img, sv, it->second.format, ext.width, ext.height};
    if (PresentDumpDue()) {
        DumpPresented(display.image, display.width, display.height, display.format);
    }
    return true;
}

bool TemporalUpscaler::PresentDumpDue() {
    // Diagnostic capture of the actual completed display buffer, including native UI.
    // BB_PRESENT_DUMP_COUNT=N: the trigger dumps N consecutive frames (temporal stability).
    static const char* dump = std::getenv("BB_PRESENT_DUMP_TRIGGER");
    static const int dump_count = [] {
        const char* env = std::getenv("BB_PRESENT_DUMP_COUNT");
        return env ? std::max(1, std::atoi(env)) : 1;
    }();
    if (dump && present_dump_remaining == 0 && std::remove(dump) == 0) {
        present_dump_remaining = dump_count;
    }
    if (present_dump_remaining == 0) {
        return false;
    }
    --present_dump_remaining;
    return true;
}

void TemporalUpscaler::DumpPresented(vk::Image image, u32 width, u32 height, vk::Format format) {
    scheduler.EndRendering();
    const bool bgra = format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb;
    DumpImages(instance, scheduler, scheduler.CommandBuffer(), present_dump_index++,
               {{image, width, height, 4, "present", bgra ? "bgra" : "rgba"}});
}

} // namespace Vulkan

namespace Vulkan {

bool TemporalUpscaler::UseFsr4() const {
    const int selected = BbSettings::EffectiveUpscaler();
    const bool supported = selected == BbSettings::UpscalerFsr411
                               ? BbSettings::Get().fsr411_supported.load()
                               : instance.IsFsr4Int8Supported();
    return BbSettings::IsFsr4(selected) && supported && !fsr4_failed;
}

bool TemporalUpscaler::RecordFsr4(vk::CommandBuffer cmdbuf, Fsr4Upscaler::Image color,
                                  Fsr4Upscaler::Image depth, u32 w, u32 h, u32 ow, u32 oh,
                                  float frame_ms) {
    const auto& settings = BbSettings::Get();
    // Same jitter convention as FSR 3; the menu (or toggle 1 << 26) flips it for tests.
    const float sign =
        BbToggle::Disabled(1u << 26) != settings.fsr4_invert_jitter.load() ? -1.0f : 1.0f;
    const bool ok = fsr4->Record({
        .cmdbuf = cmdbuf,
        .color = color,
        .depth = depth,
        .motion = {vk::Image(motion_image), *motion_view, w, h},
        .output = {vk::Image(output_image), *output_view, ow, oh},
        .render_width = w,
        .render_height = h,
        .preset = applied_preset,
        .jitter = {sign * jitter[0], sign * jitter[1]},
        .frame_ms = frame_ms,
        .near_plane = camera_motion.Near(),
        .far_plane = 3000.0f,
        .vertical_fov = camera_motion.VerticalFov(),
        .sharpness = std::min(settings.sharpness.load(), 1.0f),
        .sharpen = settings.sharpen,
        .reset = reset,
        .auto_exposure = settings.fsr4_auto_exposure,
    });
    // The menu shows the reason; it outlives this frame (FSR 4 keeps its last message).
    static std::string shown;
    const char* problem = fsr4->Problem();
    if (!problem) {
        BbSettings::Get().fsr4_problem = nullptr;
    } else if (shown != problem) {
        shown = problem;
        static std::array<std::string, 8> kept;
        static u32 next = 0;
        kept[next] = shown;
        BbSettings::Get().fsr4_problem = kept[next].c_str();
        next = (next + 1) % kept.size();
    }
    if (!ok && fsr4->Fatal()) {
        std::printf("Upscaler: falling back to FSR 3.1\n");
        BbSettings::Get().upscaler = BbSettings::UpscalerFsr3;
        fsr4_failed = true; // EnsureResources creates the FSR 3 context next frame
        reset = true;
    }
    return ok;
}

bool TemporalUpscaler::UseDlss() const {
    const Dlss* dlss = Dlss::Get();
    return BbSettings::EffectiveUpscaler() == BbSettings::UpscalerDlss && dlss && dlss->Available() &&
           !dlss_failed;
}

bool TemporalUpscaler::WantsDlssRr() const {
    if (!UseDlss() || dlss_rr_failed || !BbSettings::EffectiveDlssRrActive()) {
        return false;
    }
    const Dlss* dlss = Dlss::Get();
    return dlss && dlss->RrAvailable();
}

void TemporalUpscaler::EnsureDlssRrGuideResources(u32 w, u32 h) {
    if (w == 0u || h == 0u) {
        return;
    }
    const auto device = instance.GetDevice();
    if (!rr_guide_pipeline) {
        std::array<vk::DescriptorSetLayoutBinding, 12> bindings{};
        for (u32 i = 0; i < 6; ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eSampledImage,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        for (u32 i = 6; i < 8; ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eSampler,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        for (u32 i = 8; i < 12; ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eStorageImage,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        rr_guide_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = 96u,
        };
        rr_guide_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*rr_guide_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
        const auto module = CompileSPV(DLSS_RR_GUIDE_PREP_COMP, device);
        rr_guide_pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *rr_guide_pipeline_layout,
                }));
        device.destroyShaderModule(module);
        rr_point_sampler = Check(device.createSamplerUnique({
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        }));
        rr_linear_sampler = Check(device.createSamplerUnique({
            .magFilter = vk::Filter::eLinear,
            .minFilter = vk::Filter::eLinear,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        }));
    }
    if (rr_diff_albedo_image && rr_guides_w == w && rr_guides_h == h) {
        return;
    }
    if (rr_diff_albedo_image) {
        // Must flush + wait the current command buffer too (not only submitted work), because an
        // in-flight open command buffer may already reference the previous guide VkImages.
        scheduler.Finish();
    }
    const auto allocator = instance.GetAllocator();
    const auto make_img = [&](VideoCore::HostImage& img, vk::UniqueImageView& view, vk::Format fmt) {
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
            .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = vk::Image(img),
            .viewType = vk::ImageViewType::e2D,
            .format = fmt,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    };
    // Use 10-bit linear A2B10G10R10_UNORM for bounded [0,1] Diffuse & Specular Albedo guides
    // (halves albedo VRAM & memory bandwidth vs RGBA16F with zero 8-bit dark-stone banding).
    make_img(rr_diff_albedo_image, rr_diff_albedo_view, vk::Format::eA2B10G10R10UnormPack32);
    make_img(rr_spec_albedo_image, rr_spec_albedo_view, vk::Format::eA2B10G10R10UnormPack32);
    make_img(rr_normal_rough_image, rr_normal_rough_view, vk::Format::eR16G16B16A16Sfloat);
    make_img(rr_spec_hit_image, rr_spec_hit_view, vk::Format::eR16Sfloat);
    rr_guides_w = w;
    rr_guides_h = h;
    // 2 * A2B10G10R10 (4 B/px) + 1 * RGBA16F (8 B/px) + 1 * R16F (2 B/px) = 18 B/px.
    const u64 guide_bytes = u64(w) * u64(h) * 18ull;
    BbStats::dlss_rr_guide_vram_bytes.store(guide_bytes, std::memory_order_relaxed);
    std::printf("DLSS-RR: guide buffers %ux%u (%.1f MiB)\n", w, h,
                double(guide_bytes) / (1024.0 * 1024.0));
}

void TemporalUpscaler::ReleaseDlssRrGuideResources(bool finish_gpu) {
    const bool had_any = bool(rr_diff_albedo_image) || bool(rr_spec_albedo_image) ||
                         bool(rr_normal_rough_image) || bool(rr_spec_hit_image) ||
                         dlss_rr_feature_live;
    if (!had_any) {
        BbStats::dlss_rr_guide_vram_bytes.store(0ull, std::memory_order_relaxed);
        BbStats::dlss_rr_active.store(false, std::memory_order_relaxed);
        return;
    }
    if (finish_gpu) {
        // Always flush + wait the active command buffer before destroying VkImages/VkImageViews
        // so no unsubmitted CaptureDlssRrGuides() dispatch can ever execute on freed handles.
        scheduler.Finish();
    }
    if (dlss_rr_feature_live) {
        if (Dlss* dlss = Dlss::Get()) {
            dlss->ReleaseRrFeature();
        }
        dlss_rr_feature_live = false;
    }
    rr_diff_albedo_view.reset();
    rr_spec_albedo_view.reset();
    rr_normal_rough_view.reset();
    rr_spec_hit_view.reset();
    rr_diff_albedo_image = VideoCore::HostImage{};
    rr_spec_albedo_image = VideoCore::HostImage{};
    rr_normal_rough_image = VideoCore::HostImage{};
    rr_spec_hit_image = VideoCore::HostImage{};
    rr_guides_w = rr_guides_h = 0;
    rr_guides_ready = false;
    rr_guides_has_hit_dist = false;
    rr_missed_guide_frames = 0;
    BbStats::dlss_rr_guide_vram_bytes.store(0ull, std::memory_order_relaxed);
    BbStats::dlss_rr_active.store(false, std::memory_order_relaxed);
}

void TemporalUpscaler::CaptureDlssRrGuides(vk::ImageView depth_view, vk::ImageLayout depth_layout,
                                           vk::ImageView normal_view, vk::ImageLayout normal_layout,
                                           vk::ImageView mat_view, vk::ImageLayout mat_layout,
                                           vk::ImageView g0_view, vk::ImageLayout g0_layout,
                                           vk::ImageView g2_view, vk::ImageLayout g2_layout,
                                           vk::ImageView spec_hit_view, u32 render_w,
                                           u32 render_h) {
    rr_guides_ready = false;
    rr_guides_has_hit_dist = false;
    if (!WantsDlssRr() || !depth_view || !normal_view || !mat_view || !g2_view || render_w == 0u ||
        render_h == 0u) {
        return;
    }
    const auto cam = camera_motion.SnapshotForSsr();
    if (!cam.valid) {
        return;
    }
    scheduler.EndRendering();
    EnsureDlssRrGuideResources(render_w, render_h);
    if (!rr_guide_pipeline || !rr_diff_albedo_view || !rr_spec_albedo_view ||
        !rr_normal_rough_view || !rr_spec_hit_view) {
        return;
    }

    struct GuidePrepPush {
        float inv_view_row0[4];
        float inv_view_row1[4];
        float inv_view_row2[4];
        float proj[4];
        float inv_res[2];
        float jitter_uv[2];
        u32 width;
        u32 height;
        u32 flags;
        u32 pad0;
    };
    static_assert(sizeof(GuidePrepPush) == 96u);

    GuidePrepPush pc{};
    for (int i = 0; i < 4; ++i) {
        pc.inv_view_row0[i] = cam.inv_view[i];
        pc.inv_view_row1[i] = cam.inv_view[4 + i];
        pc.inv_view_row2[i] = cam.inv_view[8 + i];
        pc.proj[i] = cam.proj[i];
    }
    pc.inv_res[0] = 1.0f / float(render_w);
    pc.inv_res[1] = 1.0f / float(render_h);
    pc.jitter_uv[0] = cam.jitter[0] / float(render_w);
    pc.jitter_uv[1] = cam.jitter[1] / float(render_h);
    pc.width = render_w;
    pc.height = render_h;
    const bool has_spec_hit = bool(spec_hit_view);
    const bool has_spec_f0 = bool(g0_view);
    pc.flags = (has_spec_hit ? 1u : 0u) | (has_spec_f0 ? 2u : 0u);

    const vk::Image img_d = vk::Image(rr_diff_albedo_image);
    const vk::Image img_s = vk::Image(rr_spec_albedo_image);
    const vk::Image img_n = vk::Image(rr_normal_rough_image);
    const vk::Image img_h = vk::Image(rr_spec_hit_image);
    const vk::ImageView v_d = *rr_diff_albedo_view;
    const vk::ImageView v_s = *rr_spec_albedo_view;
    const vk::ImageView v_n = *rr_normal_rough_view;
    const vk::ImageView v_h = *rr_spec_hit_view;
    const vk::ImageView v_g0_safe = has_spec_f0 ? g0_view : g2_view;
    const vk::ImageLayout l_g0_safe = has_spec_f0 ? g0_layout : g2_layout;
    const vk::ImageView v_hit_safe = has_spec_hit ? spec_hit_view : depth_view;
    const vk::ImageLayout l_hit_safe =
        has_spec_hit ? vk::ImageLayout::eShaderReadOnlyOptimal : depth_layout;
    const vk::Sampler pt_s = *rr_point_sampler;
    const vk::Sampler ln_s = *rr_linear_sampler;
    const vk::Pipeline pipe = *rr_guide_pipeline;
    const vk::PipelineLayout playout = *rr_guide_pipeline_layout;

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Aa_Upscaler);
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const auto make_b = [](vk::Image image, vk::ImageLayout old_l,
                               vk::PipelineStageFlags2 src_s, vk::AccessFlags2 src_a,
                               vk::ImageLayout new_l, vk::PipelineStageFlags2 dst_s,
                               vk::AccessFlags2 dst_a) {
            return vk::ImageMemoryBarrier2{
                .srcStageMask = src_s,
                .srcAccessMask = src_a,
                .dstStageMask = dst_s,
                .dstAccessMask = dst_a,
                .oldLayout = old_l,
                .newLayout = new_l,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
        };
        const auto all = vk::PipelineStageFlagBits2::eAllCommands;
        const auto cs = vk::PipelineStageFlagBits2::eComputeShader;
        const std::array<vk::ImageMemoryBarrier2, 4> pre{{
            make_b(img_d, vk::ImageLayout::eUndefined, all,
                   vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite),
            make_b(img_s, vk::ImageLayout::eUndefined, all,
                   vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite),
            make_b(img_n, vk::ImageLayout::eUndefined, all,
                   vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite),
            make_b(img_h, vk::ImageLayout::eUndefined, all,
                   vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite),
        }};
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = u32(pre.size()), .pImageMemoryBarriers = pre.data()});

        const std::array<vk::DescriptorImageInfo, 12> infos{{
            {.imageView = depth_view, .imageLayout = depth_layout},
            {.imageView = normal_view, .imageLayout = normal_layout},
            {.imageView = mat_view, .imageLayout = mat_layout},
            {.imageView = v_g0_safe, .imageLayout = l_g0_safe},
            {.imageView = g2_view, .imageLayout = g2_layout},
            {.imageView = v_hit_safe, .imageLayout = l_hit_safe},
            {.sampler = pt_s},
            {.sampler = ln_s},
            {.imageView = v_d, .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = v_s, .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = v_n, .imageLayout = vk::ImageLayout::eGeneral},
            {.imageView = v_h, .imageLayout = vk::ImageLayout::eGeneral},
        }};
        std::array<vk::WriteDescriptorSet, 12> writes{};
        for (u32 i = 0; i < 12; ++i) {
            writes[i] = {
                .dstBinding = i,
                .descriptorCount = 1,
                .descriptorType = i < 6   ? vk::DescriptorType::eSampledImage
                                  : i < 8 ? vk::DescriptorType::eSampler
                                          : vk::DescriptorType::eStorageImage,
                .pImageInfo = &infos[i],
            };
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, playout, 0, writes);
        cmdbuf.pushConstants(playout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
        cmdbuf.dispatch((render_w + 7u) / 8u, (render_h + 7u) / 8u, 1u);

        const std::array<vk::ImageMemoryBarrier2, 4> post{{
            make_b(img_d, vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, all, vk::AccessFlagBits2::eShaderRead),
            make_b(img_s, vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, all, vk::AccessFlagBits2::eShaderRead),
            make_b(img_n, vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, all, vk::AccessFlagBits2::eShaderRead),
            make_b(img_h, vk::ImageLayout::eGeneral, cs, vk::AccessFlagBits2::eShaderWrite,
                   vk::ImageLayout::eGeneral, all, vk::AccessFlagBits2::eShaderRead),
        }};
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = u32(post.size()), .pImageMemoryBarriers = post.data()});
    });

    rr_guides_ready = true;
    rr_guides_has_hit_dist = has_spec_hit;
}

bool TemporalUpscaler::RecordDlss(vk::CommandBuffer cmdbuf, const Dlss::Resource& color,
                                  const Dlss::Resource& depth, u32 w, u32 h, u32 ow, u32 oh,
                                  float frame_ms, bool hdr) {
    Dlss* dlss = Dlss::Get();
    const auto& s_dlss = BbSettings::Get();
    const float sign = BbToggle::Disabled(1u << 26) ? -1.0f : 1.0f;
    const int quality = Dlss::QualityForScale(float(ow) / float(w));

    // Stage PT-4A: Unified NVIDIA DLSS 3.5 / 4 Ray Reconstruction path when DLSS/DLAA + RT/PT are
    // active and full-render-res G-Buffer guides were prepared this frame.
    const bool try_rr =
        WantsDlssRr() && hdr && rr_guides_ready && rr_guides_w == w && rr_guides_h == h &&
        bool(rr_diff_albedo_image) && bool(rr_spec_albedo_image) && bool(rr_normal_rough_image);
    if (try_rr) {
        const int rr_preset = BbSettings::EffectiveDlssRrPreset();
        const Dlss::RrFeatureDesc rr_desc{w, h, ow, oh, quality, hdr, rr_preset,
                                          /*roughness_packed=*/true};
        bool rr_ok = true;
        if (!dlss->HasRrFeature(rr_desc)) {
            scheduler.WaitSubmittedWork();
            if (dlss_sr_feature_live) {
                dlss->ReleaseFeature();
                dlss_sr_feature_live = false;
            }
            dlss->ReleaseRrFeature();
            rr_ok = dlss->CreateRrFeature(cmdbuf, rr_desc);
            dlss_rr_feature_live = rr_ok;
            reset = true;
        } else if (dlss_sr_feature_live) {
            // Release fallback SR feature once RR resumes after a transient missed-guide frame.
            scheduler.WaitSubmittedWork();
            dlss->ReleaseFeature();
            dlss_sr_feature_live = false;
        }
        if (rr_ok) {
            Dlss::RrFrame rr_frame{};
            rr_frame.color = color;
            rr_frame.depth = depth;
            rr_frame.motion = {vk::Image(motion_image), *motion_view, vk::Format::eR16G16Sfloat,
                               vk::ImageAspectFlagBits::eColor, w, h};
            rr_frame.diffuse_albedo = {vk::Image(rr_diff_albedo_image), *rr_diff_albedo_view,
                                       vk::Format::eA2B10G10R10UnormPack32,
                                       vk::ImageAspectFlagBits::eColor, w, h};
            rr_frame.specular_albedo = {vk::Image(rr_spec_albedo_image), *rr_spec_albedo_view,
                                        vk::Format::eA2B10G10R10UnormPack32,
                                        vk::ImageAspectFlagBits::eColor, w, h};
            rr_frame.normals = {vk::Image(rr_normal_rough_image), *rr_normal_rough_view,
                                vk::Format::eR16G16B16A16Sfloat,
                                vk::ImageAspectFlagBits::eColor, w, h};
            rr_frame.has_matrices =
                camera_motion.ComputeDlssRrMatrices(rr_frame.world_to_view, rr_frame.view_to_clip);
            if (rr_guides_has_hit_dist && rr_spec_hit_image && rr_spec_hit_view) {
                rr_frame.specular_hit_distance = {vk::Image(rr_spec_hit_image), *rr_spec_hit_view,
                                                  vk::Format::eR16Sfloat,
                                                  vk::ImageAspectFlagBits::eColor, w, h};
            }
            rr_frame.output = {vk::Image(output_image), *output_view,
                               vk::Format::eR16G16B16A16Sfloat, vk::ImageAspectFlagBits::eColor,
                               ow, oh};
            rr_frame.jitter_x = sign * jitter[0];
            rr_frame.jitter_y = sign * jitter[1];
            rr_frame.reset = reset;
            rr_frame.frame_ms = frame_ms;
            rr_ok = dlss->EvaluateRr(cmdbuf, rr_frame);
        }
        if (rr_ok) {
            rr_missed_guide_frames = 0;
            BbStats::dlss_rr_active.store(true, std::memory_order_relaxed);
            BbStats::dlss_rr_preset_used.store(rr_preset, std::memory_order_relaxed);
            return true;
        }
        std::printf("Upscaler: DLSS-RR failed; falling back to standard DLSS Super Resolution\n");
        dlss_rr_failed = true;
        // Defer ReleaseRrFeature() to OnFrameStart() after this command buffer finishes executing.
        BbStats::dlss_rr_active.store(false, std::memory_order_relaxed);
        reset = true;
    } else {
        BbStats::dlss_rr_active.store(false, std::memory_order_relaxed);
        if (dlss_rr_feature_live) {
            // Keep NGX RR alive across brief missed-guide frames (e.g. cutscene/fade transitions)
            // when RR is still requested, avoiding GPU WaitIdle + destroy/recreate stutters.
            const bool release_now = !WantsDlssRr() || (++rr_missed_guide_frames >= 30u);
            if (release_now) {
                scheduler.WaitSubmittedWork();
                dlss->ReleaseRrFeature();
                dlss_rr_feature_live = false;
                rr_missed_guide_frames = 0;
                reset = true;
            }
        }
    }

    const int dlss_preset = [&] {
        const int p = std::max(0, s_dlss.dlss_preset.load());
        if (s_dlss.upscaler.load() == BbSettings::UpscalerOff) {
            const int aa = s_dlss.aa_mode.load();
            if (aa == BbSettings::AaDlaaCnn) return 6;
            if (aa == BbSettings::AaDlaa) return 11;
        }
        return p;
    }();
    const Dlss::FeatureDesc desc{w, h, ow, oh, quality, hdr, dlss_preset};
    bool ok = true;
    if (!dlss->HasFeature(desc)) {
        // The previous feature may still be in use by submitted work; `cmdbuf` stays open.
        scheduler.WaitSubmittedWork();
        dlss->ReleaseFeature();
        ok = dlss->CreateFeature(cmdbuf, desc);
        dlss_sr_feature_live = ok;
        reset = true;
    }
    if (ok) {
        // The jitter and motion vectors FSR 3 gets: render pixels, current to previous.
        ok = dlss->Evaluate(cmdbuf, {
            .color = color,
            .depth = depth,
            .motion = {vk::Image(motion_image), *motion_view, vk::Format::eR16G16Sfloat,
                       vk::ImageAspectFlagBits::eColor, w, h},
            .output = {vk::Image(output_image), *output_view, vk::Format::eR16G16B16A16Sfloat,
                       vk::ImageAspectFlagBits::eColor, ow, oh},
            .jitter_x = sign * jitter[0],
            .jitter_y = sign * jitter[1],
            .reset = reset,
            .frame_ms = frame_ms,
            .sharpness = 0.0f,
        });
    }
    if (!ok) {
        std::printf("Upscaler: DLSS failed; falling back to FSR 3.1\n");
        BbSettings::Get().upscaler = BbSettings::UpscalerFsr3;
        dlss_failed = true; // EnsureResources creates the FSR 3 context next frame
        reset = true;
    }
    return ok;
}

} // namespace Vulkan

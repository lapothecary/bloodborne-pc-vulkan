// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/presenter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <limits>
#ifdef __linux__
#include <sys/prctl.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <vk_mem_alloc.h>

#include "bbport_coop_hud.h"
#include "bbport_fast_load.h"
#include "bbport_frame_rate.h"
#include "bbport_frame_trace.h"
#include "bbport_game_menu.h"
#include "bbport_guest_hooks.h"
#include "bbport_overlay.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_timeline.h"
#include "bbport_toggles.h"
#include "core/emulator_settings.h"
#include "platform/videoout/display.h"
#include "sdl_window.h"
#include "textures/image.h"
#include "textures/texture_cache.h"
#include "upscale/vk_frame_generation.h"
#include "upscale/vk_temporal_upscaler.h"
#include "render/present_pacing.h"
#include "render/win32_vblank_watch.h"
#include "render/rasterizer.h"
#include "render/shader_hle.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_native_postfx.h"
#include "vulkan/low_latency.h"
#include "vulkan/platform.h"

namespace Vulkan {

std::atomic<u64> g_last_completed_frame_draws{0};

namespace {

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

/// How the display buffer is read: its format as a view (the 10-bit sRGB one has no sRGB
/// Vulkan format: it is decoded in the encode pass).
/// The shown frame's aspect (bbgpu_frame_aspect): any thread.
std::atomic<float> shown_aspect{16.0f / 9.0f};

vk::Format FrameViewFormat(BbVideoOut::PixelFormat format) {
    switch (format) {
    case BbVideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case BbVideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case BbVideoOut::PixelFormat::A2R10G10B10:
    case BbVideoOut::PixelFormat::A2R10G10B10Srgb:
    case BbVideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        UNREACHABLE_MSG("display buffer format {:#x}", u32(format));
    }
}

/// `frame` fitted into `target` keeping its aspect, centered.
vk::Rect2D Letterbox(vk::Extent2D frame, vk::Extent2D target) {
    const float frame_aspect = float(frame.width) / float(frame.height);
    const float target_aspect = float(target.width) / float(target.height);
    vk::Extent2D size = target;
    if (frame_aspect > target_aspect) {
        size.height = u32(float(target.width) / frame_aspect);
    } else {
        size.width = u32(float(target.height) * frame_aspect);
    }
    return {{s32(target.width - size.width) / 2, s32(target.height - size.height) / 2}, size};
}

/// BB_FRAMES_AHEAD (default 1): how many guest frames the command processor thread may run
/// ahead of the GPU (0: unbounded).
u32 FramesAhead() {
    static const u32 value = [] {
        const char* env = std::getenv("BB_FRAMES_AHEAD");
        return env ? u32(std::max(0, std::atoi(env))) : 1u;
    }();
    return value;
}

/// BB_PRESENT_GPU_WAIT=0/1: on uncapped frames, wait for the present blit to finish on GPU
/// before vkQueuePresentKHR. Defaults to ON on AMD's Windows proprietary driver (which otherwise
/// busy-polls CPU inside vkQueuePresentKHR until the blit completes) and OFF elsewhere so
/// uncapped throughput stays completely unthrottled.
bool UncappedGpuWaitEnabled(const Instance& instance) noexcept {
    static const bool enabled = [&] {
        const char* env = std::getenv("BB_PRESENT_GPU_WAIT");
        if (env && env[0] != '\0') {
            return env[0] != '0';
        }
#ifdef _WIN32
        return instance.GetDriverID() == vk::DriverId::eAmdProprietary;
#else
        return false;
#endif
    }();
    return enabled;
}

/// BB_PRESENT_BLIT_OWN_QUEUE=1: opt-in AMD dedicated `q1` blit+present path (never stalls `q0`
/// behind SharedQueueBlitOrderGate; pairs with `present_scheduler` GPU wait before Present).
/// Default OFF so proven 90 FPS capped & RX 9070 XT anti-sawtooth ordering stays intact until
/// validated on AMD Windows hardware.
bool PresentBlitOwnQueueEnabled(const Instance& instance) noexcept {
    static const bool enabled = [&] {
        const char* env = std::getenv("BB_PRESENT_BLIT_OWN_QUEUE");
        if (!env || env[0] != '1') {
            return false;
        }
        return instance.GetVendorID() != 0x10deu && instance.HasDedicatedPresentGraphicsQueue();
    }();
    return enabled;
}

/// On Windows NVIDIA, third-party OSD layers (RTSS, Steam Overlay, Discord) hook
/// vkQueuePresentKHR on `q1` and draw their overlay without waiting on `q0`'s blit unless the CPU
/// has waited for `pres_tick` first (causing OSD flicker/vanishing). Re-checked lazily every 120
/// frames in case an overlay attaches after startup. Override via BB_OSD_BLIT_WAIT=0|1.
bool NvidiaOsdBlitWaitNeeded(const Instance& instance) noexcept {
#ifdef _WIN32
    static const int env_override = [] {
        const char* e = std::getenv("BB_OSD_BLIT_WAIT");
        if (!e || e[0] == '\0') {
            return -1;
        }
        return e[0] != '0' ? 1 : 0;
    }();
    if (env_override >= 0) {
        return env_override != 0;
    }
    if (instance.GetVendorID() != 0x10deu || !instance.HasDedicatedPresentGraphicsQueue()) {
        return false;
    }
    static u32 probe_counter = 0;
    static bool cached_hooked = false;
    if ((probe_counter++ % 120u) == 0u) {
        cached_hooked = (GetModuleHandleA("RTSSHooks64.dll") != nullptr) ||
                        (GetModuleHandleA("GameOverlayRenderer64.dll") != nullptr) ||
                        (GetModuleHandleA("DiscordHook64.dll") != nullptr);
    }
    return cached_hooked;
#else
    (void)instance;
    return false;
#endif
}

void WaitFence(vk::Device device, vk::Fence fence) {
    while (true) {
        const vk::Result result = device.waitForFences(fence, true, std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            return;
        }
        if (result != vk::Result::eTimeout) {
            Check<"wait for a frame">(result);
        }
    }
}

} // namespace

Presenter::Presenter(Frontend::WindowSDL& window_, BbCp::CommandProcessor* cp_)
    : window{window_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      cp{cp_}, draw_scheduler{instance, true},
      present_scheduler{instance, false, PresentBlitOwnQueueEnabled(instance)},
      swapchain{instance, window}, splash{instance, present_scheduler, swapchain},
      runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, cp)},
      texture_cache{rasterizer->GetTextureCache()},
      encode_pass{instance.GetDevice(), swapchain.GetSurfaceFormat().format} {
    const vk::Device device = instance.GetDevice();
    const u32 count = swapchain.GetImageCount();
    const u32 ahead = FramesAhead();
    const int env_frames = [] {
        const char* env = std::getenv("BB_PRESENT_FRAMES");
        return (env && env[0] != '\0') ? std::atoi(env) : 0;
    }();
    const bool uncapped_gpu_wait = UncappedGpuWaitEnabled(instance);
    const u32 frame_count =
        PresentPacing::ComputePresenterFrameCount(count, ahead, env_frames, uncapped_gpu_wait);
    // `present_scheduler` submits its tiny (0.03-0.07 ms) present blit onto graphics queue 0 right
    // behind `Draw(N)` under `SharedQueueBlitOrderGate` (`Draw(N) -> Blit(N) -> Draw(N+1)`), while
    // `swapchain.Present()` (`vkQueuePresentKHR`) stays on dedicated `fam0 q1` when available.
    // This eliminates both shared-queue inversions (NVIDIA) and single-GFX-pipe WDDM preemption
    // sawtooth between `fam0 q0` and `fam0 q1` (AMD RDNA / Intel Arc) with 0 ms GPU bubble.
    strict_present_order =
        !PresentBlitOwnQueueEnabled(instance) &&
        PresentPacing::ShouldUseStrictBlitOrder(std::getenv("BB_PRESENT_STRICT_ORDER"));
    std::printf(
        "Presenter: %u frame slots (frames_ahead=%u, swapchain=%u, strict_order=%d, own_blit_q=%d, gpu_wait=%d)\n",
        frame_count, ahead, count, strict_present_order ? 1 : 0,
        PresentBlitOwnQueueEnabled(instance) ? 1 : 0, uncapped_gpu_wait ? 1 : 0);
    frames.resize(frame_count);
    for (u32 i = 0; i < frame_count; ++i) {
        frames[i].id = u8(i);
        frames[i].present_done = Check<"create a frame fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        free_frames.push_back(&frames[i]);
    }
    const bool initial_hdr = swapchain.GetHDR();
    hdr.store(initial_hdr, std::memory_order_relaxed);
    BbSettings::Get().hdr_swapchain_active.store(initial_hdr, std::memory_order_relaxed);
    last_hdr_meta_peak = BbSettings::Get().hdr_peak_nits.load(std::memory_order_relaxed);
    last_hdr_meta_paper = BbSettings::Get().hdr_paper_white.load(std::memory_order_relaxed);
    BbOverlay::Init(instance, swapchain.GetActiveFormat(), std::max(count, frame_count));
    BbSettings::StartExternalWatcher();
    if (rasterizer->GetPipelineCache().IsBootBakePending()) {
        RunBootBakeSplashLoop();
    }
}

void Presenter::RunBootBakeSplashLoop() {
    auto& pcache = rasterizer->GetPipelineCache();
    const auto t_start = std::chrono::steady_clock::now();
    std::printf("[bb_vulkan] Boot-Splash Precompilation started (holding Bloodborne logo until "
                "100%% ready)\n");
    std::fflush(stdout);

    auto render_one_frame = [&](float fade_alpha) {
        const u32 width = u32(window.GetWidth());
        const u32 height = u32(window.GetHeight());
        if (width == 0 || height == 0) {
            return;
        }
        if (width != swapchain.GetWidth() || height != swapchain.GetHeight() ||
            !swapchain.IsPresentable() || swapchain.NeedsRecreation()) {
            std::scoped_lock lock{Scheduler::submit_mutex};
            swapchain.Recreate(width, height);
            if (!swapchain.IsPresentable()) {
                return;
            }
        }
        if (const u64 acquire_tick = swapchain.PendingAcquireTick(); acquire_tick != 0) {
            present_scheduler.Wait(acquire_tick);
        }
        if (!swapchain.AcquireNextImage()) {
            if (!swapchain.NeedsRecreation() || !swapchain.IsPresentable()) {
                return;
            }
            {
                std::scoped_lock lock{Scheduler::submit_mutex};
                swapchain.Recreate(width, height);
            }
            if (!swapchain.IsPresentable() || !swapchain.AcquireNextImage()) {
                return;
            }
        }
        if (const u64 image_tick = swapchain.PendingImageTick(); image_tick != 0) {
            present_scheduler.Wait(image_tick);
        }
        const auto cmdbuf = present_scheduler.CommandBuffer();
        const vk::Image target = swapchain.Image();
        const vk::Extent2D extent = swapchain.GetExtent();
        const vk::ImageMemoryBarrier2 to_transfer{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = target,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_transfer});

        splash.RecordBlit(cmdbuf, target, extent);

        const bool draw_ui = fade_alpha > 0.001f;
        const vk::ImageMemoryBarrier2 after_transfer{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = draw_ui ? vk::PipelineStageFlagBits2::eColorAttachmentOutput
                                    : vk::PipelineStageFlagBits2::eNone,
            .dstAccessMask = draw_ui ? (vk::AccessFlagBits2::eColorAttachmentRead |
                                        vk::AccessFlagBits2::eColorAttachmentWrite)
                                     : vk::AccessFlagBits2::eNone,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = draw_ui ? vk::ImageLayout::eColorAttachmentOptimal
                                 : vk::ImageLayout::ePresentSrcKHR,
            .image = target,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &after_transfer});

        if (draw_ui) {
            BbOverlay::RenderBootBake(cmdbuf, swapchain.ImageView(), extent, fade_alpha);
            const vk::ImageMemoryBarrier2 to_present{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::ePresentSrcKHR,
                .image = target,
                .subresourceRange = ColorRange,
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present});
        }

        const u64 pres_tick = present_scheduler.CurrentTick();
        SubmitInfo info{};
        info.AddWait(swapchain.GetImageAcquiredSemaphore());
        info.AddSignal(swapchain.GetPresentReadySemaphore());
        present_scheduler.Flush(info);
        swapchain.NotePresentSubmitted(pres_tick);
        {
            std::scoped_lock lock{Scheduler::submit_mutex};
            if (!swapchain.Present()) {
                swapchain.Recreate(width, height);
            }
        }
    };

    while (!pcache.IsPrewarmDone()) {
        const float elapsed =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - t_start).count();
        const float fade_in = std::clamp(elapsed / 0.20f, 0.0f, 1.0f);
        render_one_frame(fade_in);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    // Smooth ~220 ms fade-out of the progress bar back into the pure Bloodborne logo before
    // releasing into eboot.bin boot (finishing on a clean pure-logo frame).
    const auto t_fade = std::chrono::steady_clock::now();
    constexpr float kFadeOutSec = 0.22f;
    for (;;) {
        const float f_elapsed =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - t_fade).count();
        const float alpha = std::clamp(1.0f - f_elapsed / kFadeOutSec, 0.0f, 1.0f);
        render_one_frame(alpha);
        if (alpha <= 0.001f) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    const double total_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    std::printf("[bb_vulkan] Boot-Splash Precompilation COMPLETE in %.2f s — entering game\n",
                total_s);
    std::fflush(stdout);
}

Presenter::~Presenter() {
    draw_scheduler.DisablePresentOrderGate();
    BbSettings::StopExternalWatcher();
    vblank_watch.Stop();
    BbFrameTrace::Shutdown();
    draw_scheduler.Finish();
    present_scheduler.Finish();
    splash.DestroyImmediate();
    const vk::Device device = instance.GetDevice();
    for (auto& frame : frames) {
        device.destroyImageView(frame.image_view);
        if (frame.image) {
            vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        }
        for (u32 slot = 0; slot < Frame::MaxInterpSlots; ++slot) {
            device.destroyImageView(frame.interp_views[slot]);
            if (frame.interp_images[slot]) {
                vmaDestroyImage(instance.GetAllocator(), frame.interp_images[slot],
                                frame.interp_allocations[slot]);
            }
            frame.interp_images[slot] = vk::Image{};
            frame.interp_views[slot] = vk::ImageView{};
            frame.interp_allocations[slot] = VmaAllocation{};
        }
        frame.interp_count = 0;
        frame.interp_backend = 0;
        device.destroyFence(frame.present_done);
    }
}

void Presenter::SetHDR(bool enable) {
    guest_hdr.store(enable, std::memory_order_relaxed);
    const bool effective =
        IsHDRSupported() &&
        (enable || BbSettings::Get().hdr_output.load(std::memory_order_relaxed));
    if (swapchain.GetHDR() != effective) {
        // Changing HDR recreates the swapchain and waits for the device: exclude queue submits.
        std::scoped_lock lock{Scheduler::submit_mutex};
        swapchain.SetHDR(effective);
        BbOverlay::SetSwapchainFormat(swapchain.GetActiveFormat());
        last_swapchain_generation =
            BbSettings::Get().swapchain_generation.load(std::memory_order_relaxed);
        last_hdr_meta_peak = BbSettings::Get().hdr_peak_nits.load(std::memory_order_relaxed);
        last_hdr_meta_paper = BbSettings::Get().hdr_paper_white.load(std::memory_order_relaxed);
        std::printf("Presenter: switched output live to %s\n",
                    effective ? "HDR10 (A2B10G10R10 ST.2084 PQ)" : "SDR (sRGB)");
    }
    hdr.store(effective, std::memory_order_release);
    BbSettings::Get().hdr_swapchain_active.store(effective, std::memory_order_release);
}

VideoCore::Image& Presenter::RegisterVideoOutSurface(
    const BbVideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
    auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
    const auto image_id = texture_cache.FindImage(desc);
    auto& image = texture_cache.GetImage(image_id);
    image.usage.vo_surface = 1u;
    return image;
}

void Presenter::RecreateFrame(Frame& frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    device.destroyImageView(frame.image_view);
    if (frame.image) {
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
    }
    const bool is_hdr = hdr.load(std::memory_order_acquire);
    const vk::Format format =
        is_hdr ? vk::Format::eA2B10G10R10UnormPack32 : swapchain.GetSurfaceFormat().format;
    const VkImageCreateInfo image_info = vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
    };
    const VmaAllocationCreateInfo alloc_info{
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage image{};
    const VkResult result = vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info,
                                           &image, &frame.allocation, nullptr);
    Check<"allocate a frame image">(vk::Result(result));
    frame.image = image;
    frame.image_view = Check<"create a frame view">(device.createImageView({
        .image = frame.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    }));
    SetObjectName(device, frame.image, "frame {}", frame.id);
    // Frame generation's frames (made on demand: most sessions never need all slots).
    for (u32 slot = 0; slot < Frame::MaxInterpSlots; ++slot) {
        device.destroyImageView(frame.interp_views[slot]);
        if (frame.interp_images[slot]) {
            vmaDestroyImage(instance.GetAllocator(), frame.interp_images[slot],
                            frame.interp_allocations[slot]);
        }
        frame.interp_images[slot] = vk::Image{};
        frame.interp_views[slot] = vk::ImageView{};
        frame.interp_allocations[slot] = VmaAllocation{};
    }
    frame.interp_count = 0;
    frame.interp_backend = 0;
    frame.width = width;
    frame.height = height;
    frame.is_hdr = is_hdr;
}

Frame* Presenter::GetRenderFrame() {
    Frame* frame;
    {
        BbSections::PauseADecodeScope pause_decode;
        BbStats::WaitTimer timer{BbStats::present_wait_ns};
        {
            std::unique_lock lock{free_mutex};
            free_cv.wait(lock, [this] { return !free_frames.empty(); });
            frame = free_frames.front();
            free_frames.pop_front();
        }
        // Its last present has finished: the image, its FSR slot and the fence are free.
        WaitFence(instance.GetDevice(), frame->present_done);
    }
    const u32 width = expected_width.load(std::memory_order_relaxed);
    const u32 height = expected_height.load(std::memory_order_relaxed);
    if (frame->width != width || frame->height != height ||
        frame->is_hdr != hdr.load(std::memory_order_acquire)) {
        RecreateFrame(*frame, width, height);
    }
    return frame;
}

void Presenter::ReleaseFrame(Frame* frame) {
    if (frame == &blank_frame) {
        return;
    }
    if (frame->blit_order_seq != 0) {
        draw_scheduler.NotifyPresentBlitSubmitted(frame->blit_order_seq);
        frame->blit_order_seq = 0;
    }
    {
        std::scoped_lock lock{free_mutex};
        free_frames.push_back(frame);
    }
    free_cv.notify_one();
}

Frame* Presenter::PrepareFrame(const BbVideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    BbTimeline::Note(BbTimeline::PipeTask, 4, draw_scheduler.CurrentTick());
    // Pack #2: Check if Rasterizer fused Bloodborne's final 1DArray Display Gamma LUT pass
    // (`ps_38d65b32`) directly into EncodePass (eliminating a full-res 1440p VRAM round-trip).
    Rasterizer::FusedGammaDisplay fused{};
    const bool can_fuse_gamma =
        attribute.attrib.pixel_format == BbVideoOut::PixelFormat::A8R8G8B8Srgb;
    const bool fused_gamma =
        can_fuse_gamma && rasterizer && rasterizer->ConsumeFusedGammaDisplay(cpu_address, fused);

    VideoCore::ImageViewInfo view_info{};
    view_info.format = FrameViewFormat(attribute.attrib.pixel_format);
    // The frame is opaque: alpha would blend it with the overlay.
    view_info.mapping.a = vk::ComponentSwizzle::eOne;

    // Scaled upscaler presets: the output-size display buffer drawn by the port.
    TemporalUpscaler::Display display{};
    auto& upscaler = rasterizer->GetUpscaler();
    const bool upscaled =
        !fused_gamma &&
        upscaler.DisplayOverride(cpu_address, display, view_info.format, view_info.mapping);
    VideoCore::ImageId image_id{};
    if (!fused_gamma && !upscaled) {
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        image_id = texture_cache.FindImage(desc);
        texture_cache.UpdateImage(image_id);
    }

    Frame* frame = GetRenderFrame();

    if (rasterizer) {
        rasterizer->FlushDeferredVsmCopy();
        rasterizer->FlushVsmBlurCopyBacks();
        rasterizer->FlushDeferredBilateralCopy();
        rasterizer->FinalizePendingCmbAlbedoOnBoundary();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*rasterizer);
    }
    // Recorded like draws, on the recording threads: CommandBuffer() would first wait for them
    // to record everything handed over before and then submit from this thread.
    draw_scheduler.EndRendering();

    vk::ImageView source{};
    vk::ImageLayout source_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageView lut1d_view{};
    vk::ImageLayout lut1d_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::Extent2D source_size{};
    if (fused_gamma) {
        source = fused.src_view;
        source_layout = fused.src_layout;
        source_size = fused.src_size;
        lut1d_view = fused.lut1d_view;
        lut1d_layout = fused.lut1d_layout;
    } else if (upscaled) {
        // S6-3: Use persistent cached sampled view owned by TemporalUpscaler::DisplayImage
        // (zero per-frame vkCreateImageView / DeferOperation(vkDestroyImageView) churn).
        source = display.sampled_view;
        source_size = vk::Extent2D{display.width, display.height};
        draw_scheduler.Record([image = display.image](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier2 to_read{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = image,
                .subresourceRange = ColorRange,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
        });
    } else {
        auto& image = texture_cache.GetImage(image_id);
        source = *image.FindView(view_info).image_view;
        source_size = vk::Extent2D{image.info.size.width, image.info.size.height};
        // BB_PRESENT_DUMP_TRIGGER for the game's own display buffer too.
        if (upscaler.PresentDumpDue()) {
            runtime.Transit(&image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eTransfer,
                            vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            upscaler.DumpPresented(image.GetImage(), source_size.width, source_size.height,
                                   view_info.format);
        }
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }
    expected_ratio.store(float(source_size.width) / float(source_size.height),
                         std::memory_order_relaxed);
    shown_aspect.store(float(source_size.width) / float(source_size.height),
                       std::memory_order_relaxed);

    const auto& bb_settings = BbSettings::Get();
    const float hdr_peak_nits =
        std::clamp(bb_settings.hdr_peak_nits.load(std::memory_order_relaxed), 300.0f, 4000.0f);
    const float hdr_paper_white =
        std::clamp(bb_settings.hdr_paper_white.load(std::memory_order_relaxed), 80.0f, 500.0f);
    const float hdr_ui_nits =
        std::clamp(bb_settings.hdr_ui_nits.load(std::memory_order_relaxed), 80.0f, 500.0f);
    const float hdr_highlight_boost =
        std::clamp(bb_settings.hdr_highlight_boost.load(std::memory_order_relaxed), 0.0f, 1.5f);
    NativePostFx::NativeHdrOutput native_hdr{};
    if (rasterizer && rasterizer->GetNativePostFx()) {
        native_hdr = rasterizer->GetNativePostFx()->ConsumeNativeHdrOutput();
    }
    const bool hdr_native_pref = bb_settings.hdr_native.load(std::memory_order_relaxed);
    // Match `pre_hud_extent == source_size` (for exact pixelwise Scaleform HUD diff) without
    // requiring `native_hdr.extent == source_size`, so Steam Deck 1280x800, ultrawide, and proxy
    // scenes stay in True 16-bit Pre-Tonemap Native HDR10 while hardware-filtering native_hdr_tex.
    const bool use_native_hdr = frame->is_hdr && hdr_native_pref && native_hdr.valid &&
                                native_hdr.hdr_view && native_hdr.pre_hud_view &&
                                native_hdr.pre_hud_extent == source_size &&
                                attribute.attrib.pixel_format !=
                                    BbVideoOut::PixelFormat::A2R10G10B10Bt2020Pq;
    // Lock strictly genuine non-3D screens (Title/Main Menu/Loading/Movies where NativePostFX
    // did NOT render a 3D frame) to paper-white (`hdr == 4`). Live 3D gameplay NEVER drops to 4.
    const bool pure_ui_hdr =
        frame->is_hdr && !use_native_hdr && !native_hdr.had_3d_scene &&
        BbSettings::NativePostFxActive() &&
        attribute.attrib.pixel_format != BbVideoOut::PixelFormat::A2R10G10B10Bt2020Pq;
    const u32 hdr_mode =
        !frame->is_hdr
            ? 0u
            : (attribute.attrib.pixel_format == BbVideoOut::PixelFormat::A2R10G10B10Bt2020Pq
                   ? 1u
                   : (use_native_hdr ? 3u : (pure_ui_hdr ? 4u : 2u)));
    const u32 hdr_flags =
        (bb_settings.hdr_compare.load(std::memory_order_relaxed) ? 1u : 0u) |
        (bb_settings.hdr_debug.load(std::memory_order_relaxed) ? 2u : 0u) |
        ((use_native_hdr && native_hdr.pre_hud_post_processed) ? 4u : 0u);
    const EncodePass::Settings encode{
        .gamma = gamma.load(std::memory_order_relaxed),
        .hdr = hdr_mode,
        .srgb_input = fused_gamma
                          ? u32(fused.needs_srgb_decode)
                          : u32(attribute.attrib.pixel_format ==
                                BbVideoOut::PixelFormat::A2R10G10B10Srgb),
        // SDR and Temporal-Upscaled HDR10 sharpening runs strictly pre-UI via AMD FidelityFX RCAS
        // (taa_sharpen.comp, FSR_RCAS_DENOISE=1, 0..2). Only Native HDR10 (hdr == 3) when no
        // post-tonemap AA/RCAS snapshot already ran sharpens here strictly from pre_hud_sdr_tex.
        .sharpen = (hdr_mode == 3u && !native_hdr.pre_hud_post_processed &&
                    BbSettings::EffectiveUpscaler() == BbSettings::UpscalerOff &&
                    bb_settings.sharpen)
                       ? std::clamp(bb_settings.sharpness.load(), 0.0f, 2.0f)
                       : 0.0f,
        .hdr_peak_nits = hdr_peak_nits,
        .hdr_paper_white = hdr_paper_white,
        .hdr_highlight_boost = hdr_highlight_boost,
        .hdr_flags = hdr_flags,
        .hdr_ui_nits = hdr_ui_nits,
    };
    const vk::ImageView nhdr_view = use_native_hdr ? native_hdr.hdr_view : vk::ImageView{};
    const vk::ImageView phud_view = use_native_hdr ? native_hdr.pre_hud_view : vk::ImageView{};
    // Numbered here, in command order; marked where the commands are recorded.
    const u32 stream = draw_scheduler.CrumbStream();
    const u32 crumb = Breadcrumbs::Enabled()
                          ? Breadcrumbs::Note(stream, {.name = "presenter encode"})
                          : 0;
    // The encode pass holds no state: frames of different submissions may be recorded on two
    // threads at once.
    GpuProfiler::HudMarkPass(&draw_scheduler, BbStats::GpuSub_Ui_RcasPresent);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&draw_scheduler)) {
        prof->Mark(fused_gamma ? 0x9A71FE20ULL : 0x9A71FE21ULL,
                   [frame, fused_gamma, sharpen = encode.sharpen, hdr_mode] {
                       return fmt::format(
                           "Presenter: EncodePass {}x{} [FusedGamma1D:{} RCAS:{} HDR:{}] [VULKAN-NATIVE]",
                           frame->width, frame->height, fused_gamma ? 1 : 0,
                           sharpen > 0.0f ? 1 : 0, hdr_mode);
                   });
    }
    draw_scheduler.Record([this, frame, source, source_layout, lut1d_view, lut1d_layout, nhdr_view,
                           phud_view, encode, stream, crumb](vk::CommandBuffer cmdbuf) {
        if (crumb) {
            Breadcrumbs::Mark(cmdbuf, stream, crumb, false);
        }
        const vk::Extent2D size{frame->width, frame->height};
        // The frame's last reader (the present blit) is done: the fence was waited for.
        const vk::ImageMemoryBarrier2 to_attachment{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .image = frame->image,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_attachment});
        encode_pass.Render(cmdbuf, source, frame->image_view, size, encode, source_layout,
                           lut1d_view, lut1d_layout, nhdr_view, phud_view);
        // Read by the present blit (or a dump) in the general layout, after a semaphore wait.
        const vk::ImageMemoryBarrier2 to_general{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = frame->image,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
        if (crumb) {
            Breadcrumbs::Mark(cmdbuf, stream, crumb, true);
        }
    });

    // Frame generation: up to 3 interpolated frames before this real frame, encoded identically
    // (including PassFusion's fused 1D Display Gamma LUT, RCAS sharpening, and SDR/HDR10 PQ curve).
    frame->interp_count = 0;
    frame->interp_backend = 0;
    std::array<FrameGeneration::Output, FrameGeneration::MaxInterpOutputs> interps{};
    int fg_backend = 0;
    const u32 interp_n =
        ((fused_gamma || upscaled) && upscaler.GetFrameGeneration())
            ? upscaler.GetFrameGeneration()->TakeOutputs(cpu_address, interps, &fg_backend)
            : 0u;
    EncodePass::Settings interp_encode = encode;
    if (interp_encode.hdr == 3u) {
        // Interpolated frames are generated from SDR ui_image without FP16 sidecars: match peak
        // luminance smoothly via BT.2390 ITMO HDR10 with identical paper_white & peak_nits.
        interp_encode.hdr = 2u;
    }
    for (u32 slot = 0; slot < std::min<u32>(interp_n, Frame::MaxInterpSlots); ++slot) {
        const auto& interp = interps[slot];
        if (interp.width == source_size.width && interp.height == source_size.height) {
            EncodeInterpolated(
                frame, slot, interp.image, interp.format, interp.width, interp.height,
                view_info.format, interp_encode, fused_gamma,
                fused.has_src_view_params ? fused.src_format : vk::Format::eUndefined,
                fused.has_src_view_params ? fused.src_mapping : vk::ComponentMapping{},
                lut1d_view, lut1d_layout);
        }
    }
    if (frame->interp_count > 0) {
        frame->interp_backend = fg_backend;
    }

    frame->frame_number =
        static_cast<u32>(BbStats::frame_number.fetch_add(1, std::memory_order_relaxed) + 1u);
    {
        static u64 prev_flip_draws = 0;
        static u64 prev_frame_draws = 0;
        const u64 cur_draws = BbStats::draws.load(std::memory_order_relaxed);
        const u64 frame_draws = cur_draws >= prev_flip_draws ? (cur_draws - prev_flip_draws) : 0ull;
        prev_flip_draws = cur_draws;
        const u64 max_recent_draws = std::max(prev_frame_draws, frame_draws);
        g_last_completed_frame_draws.store(max_recent_draws, std::memory_order_relaxed);
        BbGuestHooks::SyncFrameModelLod(max_recent_draws);
        prev_frame_draws = frame_draws;
    }
    {
        static u64 prev_sb_ns = 0;
        const u64 sb_now_ns = BbFrameRate::NowMonotonicNs();
        if (prev_sb_ns != 0 && sb_now_ns >= prev_sb_ns) {
            BbStats::last_stageb_flip_dt_ns.store(sb_now_ns - prev_sb_ns, std::memory_order_relaxed);
        }
        prev_sb_ns = sb_now_ns;
    }
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    frame->present_id = LowLatency::AssignRenderPresentId();
    frame->sim_start_ns = LowLatency::LookupFrameStartNs(frame->present_id);
    SubmitInfo info{};
    info.present_id = frame->present_id;
    info.mark_render_submit = true;
    draw_scheduler.NoteFrameEndSubmission();
    draw_scheduler.Flush(info);
    const bool gate_blit_order = PresentPacing::ShouldGateBlitOrderForFrame(
        strict_present_order, BbFastLoad::IsLoadingBurstActive(), BbFrameRate::CleanPacerEnabled(),
        BbFrameRate::Unlocked(), swapchain.IsFifoPresentMode(), BbFrameRate::TargetPeriodNs(),
        frame->interp_count > 0u, UncappedGpuWaitEnabled(instance));
    if (gate_blit_order) {
        const u64 seq = ++next_blit_order_seq;
        frame->blit_order_seq = seq;
        draw_scheduler.SetRequiredPresentOrderSeq(seq);
    } else {
        frame->blit_order_seq = 0;
    }
    LowLatency::RecordFrameGpuWork(frame->present_id, frame->ready_semaphore, frame->ready_tick);
    BbTimeline::Note(BbTimeline::PipeTask, 5, frame->ready_tick);

    // The command processor thread runs at most FramesAhead() guest frames ahead of the GPU: it
    // waits here for the frame that many flips back. When the GPU is the bottleneck it finishes
    // frames at an even rate; unbounded, the thread ran ahead and then blocked wherever a
    // resource ran out, so flips (and the guest's frame timing) came in bursts.
    if (const u32 ahead = FramesAhead()) {
        draw_scheduler.WaitPendingFrame();
        recent_frame_ticks.push_back(frame->ready_tick);
        if (recent_frame_ticks.size() > ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            draw_scheduler.DeferFrameWait(tick);
        }
    }
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    // Presented as the black bars alone: nothing to render. A blank flip of the guest still
    // ends its submission, as any flip does: the guest may wait for work recorded before it.
    if (!present_thread) {
        g_last_completed_frame_draws.store(0, std::memory_order_relaxed);
        BbGuestHooks::SyncFrameModelLod(0);
        if (rasterizer && rasterizer->GetUpscaler().GetFrameGeneration()) {
            rasterizer->GetUpscaler().GetFrameGeneration()->ResetHistory();
        }
        draw_scheduler.EndRendering();
        SubmitInfo info{};
        draw_scheduler.Flush(info);
    }
    return &blank_frame;
}

void Presenter::WaitRendered(const Frame* frame) {
    if (!frame || !frame->ready_semaphore) {
        return;
    }
    const vk::SemaphoreWaitInfo info{
        .semaphoreCount = 1,
        .pSemaphores = &frame->ready_semaphore,
        .pValues = &frame->ready_tick,
    };
    // A lost device ends the wait (the presenter reports it); a timeout waits again.
    while (instance.GetDevice().waitSemaphores(&info, 1'000'000'000) == vk::Result::eTimeout) {
    }
}

void Presenter::SetExpectedSize(u32 width, u32 height) {
    if (width == 0 || height == 0) {
        return; // minimised: keep the last size (a 0x0 frame image cannot be made, issue #31)
    }
    const float ratio = expected_ratio.load(std::memory_order_relaxed);
    if (float(width) / float(height) > ratio) {
        width = u32(float(height) * ratio);
    } else {
        height = u32(float(width) / ratio);
    }
    expected_width.store(width, std::memory_order_relaxed);
    expected_height.store(height, std::memory_order_relaxed);
}

void Presenter::EncodeInterpolated(Frame* frame, u32 slot, vk::Image image, vk::Format format,
                                   u32 width, u32 height, vk::Format display_view_format,
                                   const EncodePass::Settings& encode, bool fused_gamma,
                                   vk::Format fused_src_format,
                                   vk::ComponentMapping fused_src_mapping, vk::ImageView lut1d_view,
                                   vk::ImageLayout lut1d_layout) {
    (void)width;
    (void)height;
    if (!frame || slot >= Frame::MaxInterpSlots) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    if (!frame->interp_images[slot]) {
        const vk::Format interp_fmt =
            frame->is_hdr ? vk::Format::eA2B10G10R10UnormPack32 : swapchain.GetSurfaceFormat().format;
        const VkImageCreateInfo image_info = vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = interp_fmt,
            .extent = {frame->width, frame->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc,
        };
        const VmaAllocationCreateInfo alloc_info{
            .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        VkImage created{};
        if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &created,
                           &frame->interp_allocations[slot], nullptr) != VK_SUCCESS) {
            return;
        }
        frame->interp_images[slot] = created;
        frame->interp_views[slot] = Check<"create a frame view">(device.createImageView({
            .image = frame->interp_images[slot],
            .viewType = vk::ImageViewType::e2D,
            .format = interp_fmt,
            .subresourceRange = ColorRange,
        }));
    }
    // Match the real frame's exact view format and channel swizzle:
    // - When PassFusion (`fused_gamma`) is active, replicate `ps_38d65b32`'s sampled UNORM view
    //   format + BGRA/RGBA swizzle and apply the exact same 1D Display Gamma LUT inside EncodePass.
    // - Otherwise, view as `display_view_format` (sRGB + BGRA swizzle) just like the display buffer.
    vk::Format view_format = format;
    vk::ComponentMapping mapping{};
    if (fused_gamma) {
        view_format = (fused_src_format != vk::Format::eUndefined) ? fused_src_format : format;
        mapping = fused_src_mapping;
    } else {
        const bool rgba8 =
            format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eB8G8R8A8Unorm;
        const bool display8 = display_view_format == vk::Format::eB8G8R8A8Srgb ||
                              display_view_format == vk::Format::eR8G8B8A8Srgb;
        view_format = rgba8 && display8 ? display_view_format : format;
    }
    mapping.a = vk::ComponentSwizzle::eOne;
    // S6-3: Cache persistent sampled views for FrameGen interpolated sources instead of
    // vkCreateImageView + DeferOperation(vkDestroyImageView) every interpolated frame.
    vk::ImageView source{};
    for (const auto& cv : interp_src_views) {
        if (cv.image == image && cv.format == view_format && cv.mapping == mapping) {
            source = *cv.view;
            break;
        }
    }
    if (!source) {
        if (interp_src_views.size() >= 16u) {
            auto old = std::move(interp_src_views);
            interp_src_views.clear();
            draw_scheduler.DeferOperation([old = std::move(old)]() mutable { old.clear(); });
        }
        const vk::ImageViewUsageCreateInfo sampled_usage{
            .usage = vk::ImageUsageFlagBits::eSampled,
        };
        auto uview = Check(device.createImageViewUnique({
            .pNext = &sampled_usage,
            .image = image,
            .viewType = vk::ImageViewType::e2D,
            .format = view_format,
            .components = mapping,
            .subresourceRange = ColorRange,
        }));
        source = *uview;
        interp_src_views.push_back({image, view_format, mapping, std::move(uview)});
    }
    const vk::Image dst_image = frame->interp_images[slot];
    const vk::ImageView dst_view = frame->interp_views[slot];
    draw_scheduler.Record([this, frame, dst_image, dst_view, image, source, encode, lut1d_view,
                           lut1d_layout](vk::CommandBuffer cmdbuf) {
        const std::array<vk::ImageMemoryBarrier2, 2> before{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eCopy |
                                vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite |
                                 vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = image,
                .subresourceRange = ColorRange,
            },
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
                                vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = dst_image,
                .subresourceRange = ColorRange,
            },
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = before.data()});
        encode_pass.Render(cmdbuf, source, dst_view, {frame->width, frame->height}, encode,
                           vk::ImageLayout::eShaderReadOnlyOptimal, lut1d_view, lut1d_layout);
        const std::array<vk::ImageMemoryBarrier2, 2> after{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eNone,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = image,
                .subresourceRange = ColorRange,
            },
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = dst_image,
                .subresourceRange = ColorRange,
            },
        }};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = after.data()});
    });
    frame->interp_count = std::max(frame->interp_count, slot + 1u);
}

void Presenter::RecordPresent(vk::CommandBuffer cmdbuf, const Frame* frame, vk::Image target,
                              vk::Extent2D extent, vk::Image source) {
    const vk::Image game_img = frame ? (source ? source : frame->image) : vk::Image{};
    const vk::Extent2D game_ext =
        frame ? vk::Extent2D{frame->width, frame->height} : vk::Extent2D{0, 0};
    const bool use_splash = splash.UpdateAndShouldCover(cmdbuf, game_img, game_ext);
    const vk::ImageMemoryBarrier2 to_transfer{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .image = target,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_transfer});
    vk::Rect2D game_rect{{0, 0}, extent};
    if (use_splash) {
        splash.RecordBlit(cmdbuf, target, extent);
    } else {
        const vk::Rect2D rect =
            frame ? Letterbox({frame->width, frame->height}, extent) : vk::Rect2D{{0, 0}, {0, 0}};
        if (rect.extent.width > 0 && rect.extent.height > 0) {
            game_rect = rect;
        }
        const bool bars = rect.extent != extent;
        if (bars) {
            const vk::ClearColorValue black{std::array{0.0f, 0.0f, 0.0f, 1.0f}};
            cmdbuf.clearColorImage(target, vk::ImageLayout::eTransferDstOptimal, black, ColorRange);
        }
        if (frame) {
            if (bars) {
                const vk::MemoryBarrier2 cleared{
                    .srcStageMask = vk::PipelineStageFlagBits2::eClear,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eBlit,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &cleared});
            }
            const vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
            const vk::ImageBlit region{
                .srcSubresource = layers,
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0},
                                         vk::Offset3D{s32(frame->width), s32(frame->height), 1}},
                .dstSubresource = layers,
                .dstOffsets = std::array{vk::Offset3D{rect.offset.x, rect.offset.y, 0},
                                         vk::Offset3D{rect.offset.x + s32(rect.extent.width),
                                                      rect.offset.y + s32(rect.extent.height), 1}},
            };
            cmdbuf.blitImage(source ? source : frame->image, vk::ImageLayout::eGeneral, target,
                             vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eLinear);
        }
    }

    // The port's menu and FPS counter over the frame, at display resolution.
    // BbGameMenu::Poll() runs post-PresentKHR (after ReleaseFrame) so menu polling / INI saves
    // never delay present_scheduler.Flush() on the shared graphics queue.
    const bool overlay = BbOverlay::Visible();
    const vk::ImageMemoryBarrier2 after_transfer{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = overlay ? vk::PipelineStageFlagBits2::eColorAttachmentOutput
                                : vk::PipelineStageFlagBits2::eNone,
        .dstAccessMask = overlay ? vk::AccessFlagBits2::eColorAttachmentRead |
                                       vk::AccessFlagBits2::eColorAttachmentWrite
                                 : vk::AccessFlagBits2::eNone,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal
                             : vk::ImageLayout::ePresentSrcKHR,
        .image = target,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &after_transfer});
    if (overlay) {
        BbOverlay::Render(cmdbuf, swapchain.ImageView(), extent, game_rect);
        const vk::ImageMemoryBarrier2 to_present{
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::ePresentSrcKHR,
            .image = target,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present});
    }
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool) {
    const auto release = [&] {
        if (!is_reusing_frame) {
            ReleaseFrame(frame);
        }
    };
    const bool blank = frame == &blank_frame;
    // Track smoothed real-frame arrival interval (ns) for unified half-frame FG pacing.
    // Reset immediately on pacer_epoch changes (Alt-Tab Background FPS return, live FPS cap
    // change, or Fast Load exit) so stale low-FPS intervals (e.g. 66.7 ms at 15 FPS BG) never
    // trap Presenter in a multi-second self-braking EMA ramp or build up a queue drain overshoot.
    static u64 last_real_ns = 0;
    static u64 real_seen_epoch = 0;
    static double real_interval_ns = 16'666'667.0;
    static bool real_interval_valid = false;
    static u32 no_interp_streak = 0;
    const u64 now_ns = BbFrameRate::NowMonotonicNs();
    const u64 cur_epoch = BbFrameRate::PacerEpoch();
    const bool epoch_changed = (cur_epoch != real_seen_epoch);

    const u32 fg_n = (!blank) ? std::min<u32>(frame->interp_count, Frame::MaxInterpSlots) : 0u;
    const bool has_fg = fg_n > 0u && frame->interp_images[0];
    const int mult = has_fg ? int(fg_n + 1u) : 1;
    if (has_fg) {
        no_interp_streak = 0;
        BbStats::fg_active.store(true, std::memory_order_relaxed);
        BbStats::fg_multiplier.store(mult, std::memory_order_relaxed);
        BbStats::fg_backend.store(frame->interp_backend, std::memory_order_relaxed);
    } else if (BbSettings::EffectiveFrameGen() == BbSettings::FrameGenOff ||
               BbFastLoad::IsLoadingBurstActive() || ++no_interp_streak >= 4u) {
        BbStats::fg_active.store(false, std::memory_order_relaxed);
        BbStats::fg_multiplier.store(1, std::memory_order_relaxed);
        BbStats::fg_backend.store(0, std::memory_order_relaxed);
    }

    const u64 cap_period_ns =
        (BbFrameRate::PresentPacingEnabled() && !BbFastLoad::IsLoadingBurstActive())
            ? BbFrameRate::TargetPeriodNs()
            : 0ull;
    if (epoch_changed) {
        real_seen_epoch = cur_epoch;
        last_real_ns = now_ns;
        if (cap_period_ns > 0) {
            real_interval_ns = double(cap_period_ns) * double(mult);
            real_interval_valid = true;
        } else {
            real_interval_valid = false;
        }
    } else if (last_real_ns != 0 && now_ns > last_real_ns) {
        const double dt_ns = double(now_ns - last_real_ns);
        if (dt_ns > 2'000'000.0 && dt_ns < 100'000'000.0) {
            if (!real_interval_valid) {
                real_interval_ns = dt_ns;
                real_interval_valid = true;
            } else if (dt_ns < real_interval_ns) {
                // Track speedups faster so recovery from temporary stalls never self-brakes.
                real_interval_ns = real_interval_ns * 0.7 + dt_ns * 0.3;
            } else {
                real_interval_ns = real_interval_ns * 0.9 + dt_ns * 0.1;
            }
        }
        last_real_ns = now_ns;
    } else {
        last_real_ns = now_ns;
    }

    // BB_FRAME_GEN_ONLY=1 (diagnostics): only the interpolated frames are shown.
    static const bool only_interp = std::getenv("BB_FRAME_GEN_ONLY") != nullptr;
    if (only_interp && has_fg) {
        frame->interp_count = 0;
        bool released = false;
        PresentImage(frame, frame->interp_images[0], true, 0, true, !is_reusing_frame, &released);
        if (!released) {
            release();
        }
        return;
    }
    if (has_fg) {
        frame->interp_count = 0;
        static std::atomic<u64> shown{0};
        if (const u64 n = shown.fetch_add(fg_n, std::memory_order_relaxed) + 1u;
            n == 1 || (n / 1000) != ((n + fg_n - 1u) / 1000)) {
            std::printf("Frame generation: %llu interpolated frames shown (%dx)\n",
                        (unsigned long long)(n + fg_n - 1u), mult);
            std::fflush(stdout);
        }
        u64 slot_ns = real_interval_valid
                          ? std::clamp<u64>(static_cast<u64>(real_interval_ns / double(mult)),
                                            1'000'000ull, 50'000'000ull)
                          : 1'000'000ull;
        if (cap_period_ns > 0) {
            // When hitting cap/mult base (within ~6%), lock strictly to the display cap period so
            // all interpolated and real frames hit the exact monotonic display grid.
            const u64 cap_group_hi = cap_period_ns * u64(mult) + (cap_period_ns / 8ull);
            slot_ns = (!real_interval_valid || static_cast<u64>(real_interval_ns) <= cap_group_hi)
                          ? cap_period_ns
                          : std::max<u64>(cap_period_ns, slot_ns);
        }
        const auto pmode = swapchain.GetPresentMode();
        const bool is_fifo =
            pmode == vk::PresentModeKHR::eFifo || pmode == vk::PresentModeKHR::eFifoRelaxed;
        bool any_interp_shown = false;
        for (u32 slot = 0; slot < fg_n; ++slot) {
            const vk::Image interp_img = frame->interp_images[slot];
            if (!interp_img) {
                continue;
            }
            const bool wait_gpu = !any_interp_shown;
            const bool shown_slot =
                PresentImage(frame, interp_img, false, slot_ns, /*wait_gpu_done=*/wait_gpu);
            if (shown_slot) {
                any_interp_shown = true;
                BbStats::fg_interpolated_frames.fetch_add(1, std::memory_order_relaxed);
                if (is_fifo) {
                    const u64 after_interp_ns = BbFrameRate::NowMonotonicNs();
                    BbFrameRate::SleepUntilMonotonicNs(after_interp_ns + slot_ns, 1);
                }
            }
        }
        bool released = false;
        PresentImage(frame, {}, true, slot_ns, /*wait_gpu_done=*/!any_interp_shown,
                     !is_reusing_frame, &released);
        if (!released) {
            release();
        }
        return;
    }
    bool released = false;
    PresentImage(frame, {}, true, 0, true, !is_reusing_frame, &released);
    if (!released) {
        release();
    }
}

bool Presenter::PresentImage(Frame* frame, vk::Image source, bool last, u64 fg_slot_period_ns,
                             bool wait_gpu_done, bool release_after_present, bool* released_out) {
    const u32 width = u32(window.GetWidth());
    const u32 height = u32(window.GetHeight());
    // Nothing to present to while the window is minimised (a 0x0 surface, issue #31).
    if (width == 0 || height == 0) {
        return false;
    }
    const bool blank = frame == &blank_frame;
    const auto notify_blit_gate = [&] {
        if (!blank && frame->blit_order_seq != 0) {
            draw_scheduler.NotifyPresentBlitSubmitted(frame->blit_order_seq);
            frame->blit_order_seq = 0;
        }
    };
    // Recreate waits for the device. Recording threads must not submit to its queues meanwhile
    // (#211); the recreation after a failed present below already uses this same mutex.
    const auto recreate = [&] {
        notify_blit_gate();
        std::scoped_lock lock{Scheduler::submit_mutex};
        swapchain.Recreate(width, height);
    };
    // Live SDR <-> HDR10 swapchain switch from System -> Effects / Overlay.
    const bool want_hdr =
        swapchain.HasHDR() &&
        (guest_hdr.load(std::memory_order_relaxed) ||
         BbSettings::Get().hdr_output.load(std::memory_order_relaxed));
    if (want_hdr != swapchain.GetHDR()) {
        notify_blit_gate();
        SetHDR(guest_hdr.load(std::memory_order_relaxed));
        if (!swapchain.IsPresentable()) {
            return false;
        }
    }
    if (swapchain.GetHDR()) {
        const float cur_peak =
            BbSettings::Get().hdr_peak_nits.load(std::memory_order_relaxed);
        const float cur_paper =
            BbSettings::Get().hdr_paper_white.load(std::memory_order_relaxed);
        if (std::abs(cur_peak - last_hdr_meta_peak) > 0.5f ||
            std::abs(cur_paper - last_hdr_meta_paper) > 0.5f) {
            swapchain.UpdateHdrMetadata(cur_peak, cur_paper);
            last_hdr_meta_peak = cur_peak;
            last_hdr_meta_paper = cur_paper;
        }
    }
    // A resized window, a live VSync change, or a previously minimised surface needs a new swapchain.
    const u32 sc_gen = BbSettings::Get().swapchain_generation.load(std::memory_order_relaxed);
    if (width != swapchain.GetWidth() || height != swapchain.GetHeight() ||
        sc_gen != last_swapchain_generation || !swapchain.IsPresentable() ||
        swapchain.NeedsRecreation()) {
        last_swapchain_generation = sc_gen;
        recreate();
        if (!swapchain.IsPresentable()) {
            return false;
        }
    }
    if (!blank && frame->is_hdr != swapchain.GetHDR()) {
        // Skip the single in-flight frame rendered in the old color space to avoid a 1-frame flash.
        return false;
    }
    const u64 enter_ns = BbFrameRate::NowMonotonicNs();
    static PresentPacing::Pacer pacer{};
    static PresentPacing::MailboxCliffDetector cliff_detector{};
    static PresentPacing::CliffWatchGate cliff_gate{};
    static PresentPacing::GoogleDisplayLock google_display_lock{};
    static u64 gdl_seen_refresh_ns = 0;
    static bool prev_cliff_watch = false;
    static u32 pt_drain_counter = 0;
    static u64 pres_seen_epoch = 0;
    static u64 prev_rec_end_ns = 0;
    static u64 prev_pres_end_ns = 0;
    static const bool vblank_lock_enabled = [] {
        const char* env = std::getenv("BB_PRESENT_VBLANK_LOCK");
        return !(env && env[0] == '0');
    }();
    static u64 prev_flush_ns = 0;
    static u64 prev_pres_call_ns = 0;
    // BB_PRESENT_POST_BLIT=1 (default): submit the present blit immediately after AcquireNextImage
    // (right behind frame N's last draw submission, BEFORE waiting on GPU completion or sleeping in
    // PresentPacer) so frame N+1 can never jump ahead of frame N's blit on the shared graphics
    // queue, then wait for the blit timeline tick before pacing and vkQueuePresentKHR (0 ms work
    // left after wake). BB_PRESENT_POST_BLIT=0 restores the legacy pre-blit pacing order for A/B.
    static const bool post_blit_pace = [] {
        const char* env = std::getenv("BB_PRESENT_POST_BLIT");
        return !(env && env[0] == '0');
    }();
    static const int post_khr_env = [] {
        const char* env = std::getenv("BB_PRESENT_GATE_POST_KHR");
        if (!env || env[0] == '\0') {
            return -1;
        }
        if (env[0] == '0') {
            return 0;
        }
        if (env[0] == '2') {
            return 2;
        }
        return 1;
    }();
    const bool uncapped_gpu_wait = UncappedGpuWaitEnabled(instance);

    PresentPacing::Selection pacing{};
    bool pres_paced = false;
    bool is_fifo = swapchain.IsFifoPresentMode();
    u64 active_period_ns = 0;
    u64 wsub_ns = 0, wren_ns = 0, pace_ns = 0, pace_over_ns = 0, cushion_before_ns = 0;
    u64 paced_wake_ns = 0;
    u32 queued_before = 0;
    const bool pace_slot = !blank && (fg_slot_period_ns > 0 || (last && !source));
    if (pace_slot) {
#ifdef __linux__
        static bool pres_timerslack_set = false;
        if (!pres_timerslack_set) {
            pres_timerslack_set = true;
            prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
        }
#endif
        const auto pmode = swapchain.GetPresentMode();
        is_fifo =
            pmode == vk::PresentModeKHR::eFifo || pmode == vk::PresentModeKHR::eFifoRelaxed;
        const bool loading_burst = BbFastLoad::IsLoadingBurstActive();
        pacing = PresentPacing::SelectMode(
            is_fifo, BbFrameRate::TargetPeriodNs(), BbSettings::MonitorRefreshHz(),
            fg_slot_period_ns, BbFrameRate::PresentPacingEnabled(), loading_burst);
        if (pacing.mode != PresentPacing::Mode::Off && pacing.period_ns > 0ull) {
            active_period_ns = pacing.period_ns;
            pres_paced = true;
        }
        if (!post_blit_pace) {
            if (is_fifo && fg_slot_period_ns > 0 && wait_gpu_done) {
                // Under VSync FIFO with Frame Generation, wait for the GPU pair to finish before
                // presenting the interpolated frame so the half-frame sleep starts at true completion.
                if (frame->ready_semaphore == draw_scheduler.GetWorkSemaphore()->Handle()) {
                    draw_scheduler.WaitSubmitted(frame->ready_tick);
                }
                WaitRendered(frame);
            }
            if (pres_paced && wait_gpu_done) {
                const u64 ws_t0 = BbFrameRate::NowMonotonicNs();
                if (frame->ready_semaphore == draw_scheduler.GetWorkSemaphore()->Handle()) {
                    draw_scheduler.WaitSubmitted(frame->ready_tick);
                }
                const u64 wr_t0 = BbFrameRate::NowMonotonicNs();
                wsub_ns = wr_t0 > ws_t0 ? (wr_t0 - ws_t0) : 0ull;
                WaitRendered(frame);
                const u64 ready_done_ns = BbFrameRate::NowMonotonicNs();
                wren_ns = ready_done_ns > wr_t0 ? (ready_done_ns - wr_t0) : 0ull;
            }
        }
    }
    // Acquire the swapchain image BEFORE sleeping for the present grid (and in post-blit mode,
    // immediately before recording & submitting the present blit so frame N's blit enters the
    // graphics queue right behind frame N's draw work). A failed acquire skips cleanly without
    // touching pacer state or resetting frame->present_done.
    const u64 acq_t0 = BbFrameRate::NowMonotonicNs();
    u64 pending_acq_ns = 0ull;
    u64 pending_img_ns = 0ull;
    AcquireTimings acq_timings{};
    // Ensure the previous present_scheduler submit waiting on acquired[frame_index] has finished
    // before vkAcquireNextImageKHR re-signals it (VUID-vkAcquireNextImageKHR-semaphore-01779).
    if (const u64 acquire_tick = swapchain.PendingAcquireTick(); acquire_tick != 0) {
        const u64 pa_t0 = BbFrameRate::NowMonotonicNs();
        present_scheduler.Wait(acquire_tick);
        const u64 pa_t1 = BbFrameRate::NowMonotonicNs();
        if (pa_t1 > pa_t0) {
            pending_acq_ns += (pa_t1 - pa_t0);
        }
    }
    if (!swapchain.AcquireNextImage(&acq_timings)) {
        if (!swapchain.NeedsRecreation()) {
            // Transient 100 ms acquire timeout (e.g. blanked Wayland/Deck screen or minimized):
            // skip presenting this frame cleanly without tearing down the swapchain.
            return false;
        }
        recreate();
        if (!swapchain.IsPresentable()) {
            return false;
        }
        if (const u64 acquire_tick = swapchain.PendingAcquireTick(); acquire_tick != 0) {
            const u64 pa_t0 = BbFrameRate::NowMonotonicNs();
            present_scheduler.Wait(acquire_tick);
            const u64 pa_t1 = BbFrameRate::NowMonotonicNs();
            if (pa_t1 > pa_t0) {
                pending_acq_ns += (pa_t1 - pa_t0);
            }
        }
        if (!swapchain.AcquireNextImage(&acq_timings)) {
            // Resized faster than the swapchain can follow: this frame is skipped.
            LOG_WARNING(Render_Vulkan, "Skipping a frame: no swapchain image");
            return false;
        }
    }
    // Ensure our previous present_scheduler submit that wrote this swapchain image and signaled
    // present_ready[image_index] has also completed on the GPU before reusing it.
    if (const u64 image_tick = swapchain.PendingImageTick(); image_tick != 0) {
        const u64 pi_t0 = BbFrameRate::NowMonotonicNs();
        present_scheduler.Wait(image_tick);
        const u64 pi_t1 = BbFrameRate::NowMonotonicNs();
        if (pi_t1 > pi_t0) {
            pending_img_ns += (pi_t1 - pi_t0);
        }
    }
    const u64 acq_t1 = BbFrameRate::NowMonotonicNs();
    const u64 acq_ns = acq_t1 > acq_t0 ? (acq_t1 - acq_t0) : 0ull;
    if (acq_ns > 0) {
        BbStats::swapchain_acquire_wait_ns.fetch_add(acq_ns, std::memory_order_relaxed);
        u64 prev_max = BbStats::swapchain_acq_max_ns.load(std::memory_order_relaxed);
        if (acq_ns > prev_max) [[unlikely]] {
            while (acq_ns > prev_max &&
                   !BbStats::swapchain_acq_max_ns.compare_exchange_weak(
                       prev_max, acq_ns, std::memory_order_relaxed)) {
            }
        }
    }
    if (pending_acq_ns > 0) {
        BbStats::swapchain_acq_pending_acq_ns.fetch_add(pending_acq_ns, std::memory_order_relaxed);
    }
    if (acq_timings.acquire_khr_ns > 0) {
        BbStats::swapchain_acq_khr_ns.fetch_add(acq_timings.acquire_khr_ns,
                                                std::memory_order_relaxed);
    }
    if (acq_timings.acquire_fence_ns > 0) {
        BbStats::swapchain_acq_fence_ns.fetch_add(acq_timings.acquire_fence_ns,
                                                  std::memory_order_relaxed);
    }
    if (pending_img_ns > 0) {
        BbStats::swapchain_acq_pending_img_ns.fetch_add(pending_img_ns, std::memory_order_relaxed);
    }
    const auto run_pacer = [&](u64 ready_ns) {
        const u64 epoch = BbFrameRate::PacerEpoch();
        if (epoch != pres_seen_epoch) {
            pres_seen_epoch = epoch;
            pacer.Reset();
            cliff_detector.Reset();
            cliff_gate.Reset();
            gdl_seen_refresh_ns = 0;
            pt_drain_counter = 0;
            BbFrameRate::ClearPhaseNudge();
        }
        queued_before = BbVideoOut::QueuedPresentCount();
        const u64 sim_start_ns = (fg_slot_period_ns == 0ull) ? frame->sim_start_ns : 0ull;
        const bool allow_vb_lock =
            vblank_lock_enabled && is_fifo && fg_slot_period_ns == 0ull &&
            pacing.mode == PresentPacing::Mode::FullCap;
        if (allow_vb_lock) {
            vblank_watch.Start(window.GetWindowInfo().render_surface);
        }
        const auto vb_anchor = vblank_watch.Snapshot(allow_vb_lock);
        const u64 show_ns = pacer.ComputeTarget(
            sim_start_ns, ready_ns, pacing.mode, pacing.period_ns, queued_before,
            vb_anchor.active ? &vb_anchor : nullptr, pacing.cap_at_refresh);
        if (show_ns > ready_ns) {
            cushion_before_ns = show_ns - ready_ns;
            BbFrameRate::SleepUntilMonotonicNs(show_ns, 1);
            const u64 after_ns = BbFrameRate::NowMonotonicNs();
            if (after_ns > ready_ns) {
                pace_ns = after_ns - ready_ns;
                BbStats::present_pace_sleep_ns.fetch_add(pace_ns, std::memory_order_relaxed);
            }
            if (after_ns > show_ns) {
                pace_over_ns = after_ns - show_ns;
            }
            paced_wake_ns = after_ns;
        } else {
            paced_wake_ns = ready_ns;
        }
        pacer.NoteShown(paced_wake_ns);
    };
    if (!post_blit_pace && pres_paced) {
        run_pacer(acq_t1);
    }

    const vk::Extent2D extent = swapchain.GetExtent();
    SetExpectedSize(extent.width, extent.height);
    // Reset here, not when the frame is taken: a frame skipped above keeps its fence signaled.
    if (!blank && last) {
        Check<"reset a frame fence">(instance.GetDevice().resetFences(frame->present_done));
    }

    const auto cmdbuf = present_scheduler.CommandBuffer();
    if (!blank && last) {
        DumpFinalFrameIfDue(instance, present_scheduler, cmdbuf, frame->image, frame->width,
                            frame->height, swapchain.GetSurfaceFormat().format);
    }
    // BB_SEQUENCE_DUMP_TRIGGER=<file> (frame generation checks): the next 16 images shown, the
    // interpolated ones ("interp") and the game's ("real") in the order they are presented.
    {
        static const char* trigger = std::getenv("BB_SEQUENCE_DUMP_TRIGGER");
        static int left = 0, index = 0;
        if (trigger && left == 0 && std::remove(trigger) == 0) {
            left = 16;
            index = 0;
        }
        if (left > 0 && !blank) {
            --left;
            DumpPresented(instance, present_scheduler, cmdbuf, source ? source : frame->image,
                          frame->width, frame->height, swapchain.GetSurfaceFormat().format, index++,
                          source ? "interp" : "real");
        }
    }
    const u64 rec_t0 = BbFrameRate::NowMonotonicNs();
    RecordPresent(cmdbuf, blank ? nullptr : frame, swapchain.Image(), extent, source);
    const u64 rec_t1 = BbFrameRate::NowMonotonicNs();
    const u64 rec_ns = rec_t1 > rec_t0 ? (rec_t1 - rec_t0) : 0ull;
    if (!post_blit_pace && pres_paced && rec_ns > 1'500'000ull) {
        pacer.NoteShown(rec_t1);
    }

    // The frame's submission goes out from a recording thread (BB_ASYNC_SUBMIT); the present
    // one, waiting for it on the same queue, must not get there first.
    const u64 ws_post_t0 = BbFrameRate::NowMonotonicNs();
    if (!blank && frame->ready_semaphore == draw_scheduler.GetWorkSemaphore()->Handle()) {
        draw_scheduler.WaitSubmitted(frame->ready_tick);
    }
    const u64 fl_t0 = BbFrameRate::NowMonotonicNs();
    if (post_blit_pace) {
        wsub_ns = fl_t0 > ws_post_t0 ? (fl_t0 - ws_post_t0) : 0ull;
    }
    const u64 pres_tick = present_scheduler.CurrentTick();
    SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    if (!blank) {
        info.AddWait(frame->ready_semaphore, frame->ready_tick);
        if (last) {
            info.AddSignal(frame->present_done);
            info.present_id = frame->present_id;
        }
    }
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    present_scheduler.Flush(info);
    swapchain.NotePresentSubmitted(pres_tick);
    const bool need_blit_wait =
        post_blit_pace && !blank &&
        (pres_paced || (is_fifo && fg_slot_period_ns > 0 && wait_gpu_done) || uncapped_gpu_wait ||
         PresentBlitOwnQueueEnabled(instance));
    const bool osd_blit_wait = !blank && !need_blit_wait && NvidiaOsdBlitWaitNeeded(instance);
#ifdef _WIN32
    const bool win32_nvidia_shared_gfx =
        instance.GetVendorID() == 0x10deu && swapchain.PresentUsesGraphicsQueue();
#else
    const bool win32_nvidia_shared_gfx = false;
#endif
    const auto gate_release = PresentPacing::SelectBlitGateRelease(
        !blank && frame->blit_order_seq != 0, is_fifo, pres_paced, fg_slot_period_ns > 0,
        uncapped_gpu_wait, win32_nvidia_shared_gfx, need_blit_wait || osd_blit_wait, post_khr_env);
    if (gate_release == PresentPacing::BlitGateRelease::AfterFlush) {
        notify_blit_gate();
    }
    const u64 fl_t1 = BbFrameRate::NowMonotonicNs();
    const u64 flush_ns = fl_t1 > fl_t0 ? (fl_t1 - fl_t0) : 0ull;

    const auto release_after_gpu_wait = [&] {
        if (gate_release == PresentPacing::BlitGateRelease::AfterGpuWait && !blank &&
            frame->blit_order_seq != 0) {
            const u64 released_seq = frame->blit_order_seq;
            notify_blit_gate();
            if (swapchain.PresentUsesGraphicsQueue()) {
                draw_scheduler.YieldForGatedPendingSubmits(released_seq);
            }
        }
    };

    bool waited_blit_done = false;
    if (post_blit_pace) {
        // Wait for frame N's render + present blit to finish on GPU BEFORE sleeping in PresentPacer
        // and calling vkQueuePresentKHR. Uses present_scheduler's private timeline semaphore directly
        // (zero draw_scheduler SemSurf contention and zero pollution of CPU2 tick_wait_ns).
        u64 ready_done_ns = fl_t1;
        if (need_blit_wait) {
            present_scheduler.GetWorkSemaphore()->Wait(pres_tick);
            waited_blit_done = true;
            ready_done_ns = BbFrameRate::NowMonotonicNs();
            wren_ns = ready_done_ns > fl_t1 ? (ready_done_ns - fl_t1) : 0ull;
            release_after_gpu_wait();
        }
        if (pres_paced) {
            run_pacer(ready_done_ns);
        }
    }
    if (!blank && !waited_blit_done && osd_blit_wait) {
        present_scheduler.GetWorkSemaphore()->Wait(pres_tick);
        release_after_gpu_wait();
    }

    const u64 ll_present_id = (!blank && last) ? frame->present_id : 0ull;
    u64 pres_t0 = fl_t1;
    u64 pres_t1 = fl_t1;
    u64 pres_ns = 0;
    u64 timing_pid = 0;
    const bool cliff_eligible =
        !blank && vblank_lock_enabled && pres_paced && pacing.cap_at_refresh && !is_fifo &&
        fg_slot_period_ns == 0ull && swapchain.HasPresentTiming();
    const bool want_cliff_watch = cliff_eligible && cliff_gate.Active();
    if (prev_cliff_watch && !want_cliff_watch) {
        cliff_detector.Reset();
        pacer.ClearPhaseNudge();
        BbFrameRate::ClearPhaseNudge();
        pt_drain_counter = 0;
    }
    prev_cliff_watch = want_cliff_watch;
    const bool trace_req_timing = BbFrameTrace::ShouldRequestPresentTiming();
    const bool gdl_eligible =
        !blank && swapchain.HasGoogleDisplayTiming() && fg_slot_period_ns == 0ull &&
        BbFrameRate::EffectiveLimit() > 0 && !BbFastLoad::IsLoadingBurstActive();
    u64 desired_present_time_ns = 0;
    if (gdl_eligible) {
        const u64 hw_refresh_ns = swapchain.HardwareRefreshDurationNs();
        if (hw_refresh_ns != gdl_seen_refresh_ns) {
            gdl_seen_refresh_ns = hw_refresh_ns;
            google_display_lock.Reset(hw_refresh_ns);
        }
        desired_present_time_ns = google_display_lock.NextDesiredPresentTime(
            BbFrameRate::NowMonotonicNs(), BbFrameRate::EffectiveLimit());
    }
    const bool req_timing =
        !blank && swapchain.HasPresentTiming() &&
        (trace_req_timing || want_cliff_watch || gdl_eligible);
    {
        pres_t0 = BbFrameRate::NowMonotonicNs();
        std::unique_lock<std::mutex> lock;
        if (swapchain.PresentUsesGraphicsQueue()) {
            lock = std::unique_lock<std::mutex>{Scheduler::submit_mutex};
        }
        if (ll_present_id != 0) {
            LowLatency::MarkPresentStart(ll_present_id);
        }
        const bool ok = swapchain.Present(&timing_pid, req_timing, desired_present_time_ns);
        if (ll_present_id != 0) {
            LowLatency::MarkPresentEnd(ll_present_id);
        }
        pres_t1 = BbFrameRate::NowMonotonicNs();
        pres_ns = pres_t1 > pres_t0 ? (pres_t1 - pres_t0) : 0ull;
        if (pres_ns > 0) {
            BbStats::swapchain_present_wait_ns.fetch_add(pres_ns, std::memory_order_relaxed);
        }
        if (!ok) {
            notify_blit_gate();
            prev_flush_ns = flush_ns;
            prev_pres_call_ns = pres_ns;
            prev_pres_end_ns = pres_t1;
            cliff_detector.Reset();
            cliff_gate.Reset();
            gdl_seen_refresh_ns = 0;
            pt_drain_counter = 0;
            pacer.ClearPhaseNudge();
            BbFrameRate::ClearPhaseNudge();
            if (!lock.owns_lock()) {
                lock = std::unique_lock<std::mutex>{Scheduler::submit_mutex};
            }
            swapchain.Recreate(width, height);
            return false;
        }
    }
    // Release the Frame slot back to Stage B immediately after vkQueuePresentKHR (its present_done
    // fence was already queued in present_scheduler.Flush, so GetRenderFrame's WaitFence guarantees
    // GPU safety). None of the post-present telemetry, trace, or menu polling below touches `frame`.
    if (release_after_present && last) {
        ReleaseFrame(frame);
        if (released_out) {
            *released_out = true;
        }
    } else {
        notify_blit_gate();
    }
    // Apply pending Low Latency mode transitions (e.g. AMD Anti-Lag 2 On/Off, FPS-cap auto-pause,
    // or stall-watchdog cooldown) strictly at the swapchain frame boundary after vkQueuePresentKHR.
    LowLatency::SyncModeAtFrameBoundary();
    if (post_blit_pace && pres_paced && pres_ns > 1'500'000ull) {
        // Re-anchor if vkQueuePresentKHR itself blocked (e.g. FIFO VBlank stall) so the next
        // paced slot does not fire early.
        pacer.NoteShown(pres_t1);
    }
    BbOverlay::NotePresent(pres_t1);

    if (!blank) {
        const u64 trace_dt_ns =
            (prev_pres_end_ns != 0 && pres_t1 > prev_pres_end_ns)
                ? (pres_t1 - prev_pres_end_ns)
                : 0ull;
        cliff_gate.Update(cliff_eligible, queued_before, pace_ns, trace_dt_ns, active_period_ns);
        if (want_cliff_watch && timing_pid != 0) {
            cliff_detector.NotePresented(timing_pid, trace_dt_ns);
        }
        const bool drain_trace = BbFrameTrace::ShouldDrainPresentTiming();
        const bool trace_draining_end = drain_trace && !trace_req_timing;
        if ((drain_trace || want_cliff_watch || gdl_eligible) && swapchain.HasPresentTiming()) {
            // The swapchain present-timing queue holds 64 entries: batch drains (every 8 frames
            // for cliff watch / gamescope DisplayLock, every 16 frames for 30s trace recording,
            // every frame during the final 8-frame trace drain tail) to cut driver query traffic.
            const u32 drain_stride =
                trace_draining_end ? 1u : ((want_cliff_watch || gdl_eligible) ? 8u : 16u);
            if (++pt_drain_counter >= drain_stride) {
                pt_drain_counter = 0;
                std::array<PresentTimingSample, 32> pt_samples{};
                const u32 n_pt = swapchain.DrainPresentTimings(pt_samples);
                if (n_pt > 0) {
                    if (gdl_eligible) {
                        for (u32 i = 0; i < n_pt; ++i) {
                            const u64 vis = pt_samples[i].first_pixel_vis_ns != 0
                                                ? pt_samples[i].first_pixel_vis_ns
                                                : pt_samples[i].first_pixel_out_ns;
                            if (vis != 0) {
                                google_display_lock.NoteActualPresent(vis);
                            }
                        }
                    }
                    if (drain_trace) {
                        BbFrameTrace::OnPresentTimingsDrained(std::span{pt_samples.data(), n_pt});
                    }
                    if (want_cliff_watch) {
                        for (u32 i = 0; i < n_pt; ++i) {
                            const auto& s = pt_samples[i];
                            const u64 disp_ns = s.first_pixel_out_ns != 0 ? s.first_pixel_out_ns
                                                                          : s.first_pixel_vis_ns;
                            const auto reason = cliff_detector.ConsumeTimingSample(
                                s.present_id, disp_ns, active_period_ns);
                            if (reason != PresentPacing::MailboxCliffDetector::Reason::None &&
                                queued_before == 0u) {
                                const u64 step_ns =
                                    active_period_ns /
                                    PresentPacing::MailboxCliffDetector::kNudgeStepDivisor;
                                const u32 n_frames =
                                    PresentPacing::MailboxCliffDetector::kNudgeFrames;
                                if (step_ns > 0ull) {
                                    pacer.TriggerPhaseNudge(n_frames, step_ns);
                                    BbFrameRate::RequestPhaseNudgeNs(step_ns * u64(n_frames),
                                                                     step_ns);
                                    std::printf(
                                        "[PresentPacing] Mailbox VBlank cliff (%s, pid=%llu): "
                                        "nudging phase +%.2f ms over %u frames\n",
                                        reason == PresentPacing::MailboxCliffDetector::Reason::
                                                      MailboxDrop
                                            ? "drop"
                                            : "2x-scanout",
                                        static_cast<unsigned long long>(s.present_id),
                                        double(step_ns * u64(n_frames)) / 1e6, n_frames);
                                }
                            }
                        }
                    }
                }
            }
        } else {
            pt_drain_counter = 0;
        }
        static bool session_hdr_init = false;
        static BbFrameTrace::Meta cached_meta{};
        static vk::PresentModeKHR meta_pmode = vk::PresentModeKHR::eFifo;
        static const char* meta_ll_ptr = nullptr;
        if (!session_hdr_init) [[unlikely]] {
            session_hdr_init = true;
            cached_meta.gpu_name = instance.GetDeviceName();
            cached_meta.driver_info = vk::to_string(instance.GetDriverID());
            cached_meta.post_blit_pace = post_blit_pace;
            BbFrameTrace::NotePresentTimingSupport(swapchain.HasPresentTiming());
            char sess_hdr[384];
            const int cap_v = BbFrameRate::EffectiveLimit();
            const char* os_name =
#ifdef _WIN32
                "Windows";
#else
                "Linux";
#endif
            std::snprintf(sess_hdr, sizeof(sess_hdr),
                          "%s | %s (%s) | %s | %ux%u @ %dHz %s (%s, strict=%d) | Cap=%d | %s",
                          os_name, cached_meta.gpu_name.c_str(), cached_meta.driver_info.c_str(),
                          BbSysInfo::CpuBrandString().c_str(), extent.width, extent.height,
                          BbSettings::MonitorRefreshHz(),
                          vk::to_string(swapchain.GetPresentMode()).c_str(),
                          swapchain.PresentQueueTag(), strict_present_order ? 1 : 0, cap_v,
                          BbSysInfo::FormatActiveUpscalerLabel().c_str());
            BbHitchLog::ConfigureSession(sess_hdr);
        }

        // Single shared snapshot of draws/csm deltas reused by both FrameTrace (when active)
        // and the present-hitch detector below (eliminates double cross-core atomic sampling).
        static u64 prev_pres_draws = 0;
        static u64 prev_pres_csm_b = 0, prev_pres_csm_f = 0, prev_pres_csm_i = 0;
        static u64 prev_pres_csm_dg = 0, prev_pres_csm_sp = 0, prev_pres_csm_n = 0;
        const bool trace_active = BbFrameTrace::Active();
        auto sample_delta_u64 = [](const std::atomic<u64>& atom, u64& prev) noexcept -> u64 {
            const u64 cur = atom.load(std::memory_order_relaxed);
            const u64 d = (cur >= prev) ? (cur - prev) : 0ull;
            prev = cur;
            return d;
        };
        const u64 shared_draws = sample_delta_u64(BbStats::draws, prev_pres_draws);
        const u64 shared_csm_b = trace_active ? sample_delta_u64(BbStats::csm_static_builds, prev_pres_csm_b) : 0ull;
        const u64 shared_csm_f = trace_active ? sample_delta_u64(BbStats::csm_full_fallbacks, prev_pres_csm_f) : 0ull;
        const u64 shared_csm_i = trace_active ? sample_delta_u64(BbStats::csm_global_invals, prev_pres_csm_i) : 0ull;
        const u64 shared_csm_dg = trace_active ? sample_delta_u64(BbStats::csm_inval_drawgroup, prev_pres_csm_dg) : 0ull;
        const u64 shared_csm_sp = trace_active ? sample_delta_u64(BbStats::csm_inval_splits, prev_pres_csm_sp) : 0ull;
        const u64 shared_csm_n = trace_active ? sample_delta_u64(BbStats::csm_static_nodes_built, prev_pres_csm_n) : 0ull;

        if (trace_active) [[unlikely]] {
            const u64 trace_wait_q_ns =
                (prev_pres_end_ns != 0 && enter_ns > prev_pres_end_ns)
                    ? (enter_ns - prev_pres_end_ns)
                    : 0ull;
            BbFrameTrace::FrameRecord tr{};
            tr.present_ts_ns = pres_t1;
            tr.present_call_ns = pres_t0;
            tr.timing_present_id = timing_pid;
            tr.frame_number = (!blank && frame && frame->frame_number != 0u)
                                  ? frame->frame_number
                                  : u32(BbStats::frame_number.load(std::memory_order_relaxed));
            tr.draws = u32(shared_draws);
            tr.queued_presents = queued_before;
            tr.csm_builds = u32(shared_csm_b);
            tr.csm_fallbacks = u32(shared_csm_f);
            tr.csm_invals = u32(shared_csm_i);
            tr.csm_inval_dg = u32(shared_csm_dg);
            tr.csm_inval_splits = u32(shared_csm_sp);
            tr.csm_static_nodes = u32(shared_csm_n);
            tr.pres_dt_ms = float(double(trace_dt_ns) / 1e6);
            tr.pres_api_ms = float(double(pres_ns) / 1e6);
            tr.wait_q_ms = float(double(trace_wait_q_ns) / 1e6);
            tr.acq_ms = float(double(acq_ns) / 1e6);
            tr.rec_ms = float(double(rec_ns) / 1e6);
            tr.w_sub_ms = float(double(wsub_ns) / 1e6);
            tr.flush_ms = float(double(flush_ns) / 1e6);
            tr.w_gpu_ms = float(double(wren_ns) / 1e6);
            tr.pace_ms = float(double(pace_ns) / 1e6);
            tr.pace_over_ms = float(double(pace_over_ns) / 1e6);
            tr.main_ms = float(double(BbStats::last_main_frame_dt_ns.load(std::memory_order_relaxed)) / 1e6);
            tr.gnm_ms = float(double(BbStats::last_gnm_flip_dt_ns.load(std::memory_order_relaxed)) / 1e6);
            tr.sb_ms = float(double(BbStats::last_stageb_flip_dt_ns.load(std::memory_order_relaxed)) / 1e6);
            tr.gpu_busy_ms = float(double(BbStats::last_hw_gpu_busy_ns.load(std::memory_order_relaxed)) / 1e6);

            const auto cur_pmode = swapchain.GetPresentMode();
            if (cur_pmode != meta_pmode || cached_meta.present_mode.empty()) {
                meta_pmode = cur_pmode;
                cached_meta.present_mode = vk::to_string(cur_pmode);
            }
            const char* ll_lbl = LowLatency::StatusLabel();
            if (ll_lbl != meta_ll_ptr || cached_meta.low_latency.empty()) {
                meta_ll_ptr = ll_lbl;
                cached_meta.low_latency = ll_lbl ? ll_lbl : "None";
            }
            cached_meta.present_queue_tag = swapchain.PresentQueueTag();
            cached_meta.swapchain_images = swapchain.GetImageCount();
            cached_meta.strict_present_order = strict_present_order;
            cached_meta.width = extent.width;
            cached_meta.height = extent.height;
            cached_meta.display_hz = BbSettings::MonitorRefreshHz();
            cached_meta.hw_refresh_ns = swapchain.HardwareRefreshDurationNs();
            cached_meta.fps_cap = BbFrameRate::EffectiveLimit();
            cached_meta.present_timing_active = swapchain.HasPresentTiming();
            cached_meta.present_timing_stages = swapchain.PresentTimingStageMask();
            BbFrameTrace::OnFramePresented(tr, cached_meta, BbOverlay::MenuOpen());
        }

        static u64 prev_pres_pso_cnt = 0, prev_pres_spv_cnt = 0, prev_pres_gc_freed = 0;
            static u64 prev_pres_imgs = 0, prev_pres_img_b = 0;
            static BbHitchLog::RecentDtRing pres_dt_ring{};
            static double pres_draws_ema = 0.0;
            static double pres_dt_ema_ns = 0.0;
            static bool prev_hitch_paced = false;
            static u64 prev_hitch_period_ns = 0;
            static u64 prev_hitch_pacer_epoch = 0;
            static u32 cap_transition_skip = 0;
            const u64 delta_draws = shared_draws;
            auto pres_delta = [](const std::atomic<u64>& atom, u64& prev) noexcept -> u64 {
                const u64 cur = atom.load(std::memory_order_relaxed);
                const u64 d = (cur >= prev) ? (cur - prev) : 0ull;
                prev = cur;
                return d;
            };
            const u64 d_csm_b = trace_active ? shared_csm_b : pres_delta(BbStats::csm_static_builds, prev_pres_csm_b);
            const u64 d_csm_f = trace_active ? shared_csm_f : pres_delta(BbStats::csm_full_fallbacks, prev_pres_csm_f);
            const u64 d_csm_i = trace_active ? shared_csm_i : pres_delta(BbStats::csm_global_invals, prev_pres_csm_i);
            const u64 d_csm_dg = trace_active ? shared_csm_dg : pres_delta(BbStats::csm_inval_drawgroup, prev_pres_csm_dg);
            const u64 d_csm_sp = trace_active ? shared_csm_sp : pres_delta(BbStats::csm_inval_splits, prev_pres_csm_sp);
            const u64 d_csm_n = trace_active ? shared_csm_n : pres_delta(BbStats::csm_static_nodes_built, prev_pres_csm_n);
            const u64 d_pso_cnt = pres_delta(BbStats::hitch_pso_sync_count, prev_pres_pso_cnt);
            const u64 d_spv_cnt = pres_delta(BbStats::hitch_spv_sync_count, prev_pres_spv_cnt);
            const u64 d_gc_freed = pres_delta(BbStats::gc_freed_images, prev_pres_gc_freed);
            const u64 d_imgs = pres_delta(BbStats::images_registered, prev_pres_imgs);
            const u64 d_img_b = pres_delta(BbStats::image_upload_bytes, prev_pres_img_b);
            pres_draws_ema = pres_draws_ema * 0.9 + double(delta_draws) * 0.1;

        const bool is_focused = BbStats::window_focused.load(std::memory_order_relaxed);
        const bool is_loading = BbStats::loading_burst.load(std::memory_order_relaxed);
        const u64 anchor_now_ns = post_blit_pace ? pres_t1 : rec_t1;
        const u64 anchor_prev_ns = post_blit_pace ? prev_pres_end_ns : prev_rec_end_ns;
        if (anchor_prev_ns != 0 && anchor_now_ns > anchor_prev_ns && pres_draws_ema >= 80.0) {
            const u64 dt_ns = anchor_now_ns - anchor_prev_ns;
            if (!is_focused || is_loading) {
                if (dt_ns >= 25'000'000ull && dt_ns < 2'000'000'000ull) {
                    BbHitchLog::RecordIgnoredNonGameplay();
                }
                pres_dt_ring.Reset();
                cap_transition_skip = 3u;
            } else {
                // Reset baseline & skip transient frames on live FPS Cap, BG-30, or pacer-epoch
                // transitions so intentional short frames (e.g. 5.9 ms -> 0.44 ms when uncapping)
                // never pollute bb_hitch.log with false-positive cause=UNKNOWN entries.
                if (pres_paced != prev_hitch_paced || active_period_ns != prev_hitch_period_ns ||
                    pres_seen_epoch != prev_hitch_pacer_epoch) {
                    prev_hitch_paced = pres_paced;
                    prev_hitch_period_ns = active_period_ns;
                    prev_hitch_pacer_epoch = pres_seen_epoch;
                    pres_dt_ema_ns = 0.0;
                    pres_dt_ring.Reset();
                    cap_transition_skip = 3u;
                }
                if (pres_dt_ema_ns <= 0.0) {
                    const u64 init_floor = active_period_ns > 0 ? active_period_ns : 4'000'000ull;
                    pres_dt_ema_ns = double(std::clamp<u64>(dt_ns, init_floor, 50'000'000ull));
                }
                const u64 base_period_ns =
                    std::max<u64>(active_period_ns, static_cast<u64>(pres_dt_ema_ns));
                // Keep tight 1.6x / 0.6x pacing checks whenever an FPS cap / VBlank pace grid is active,
                // while raising the uncapped threshold so normal 10-12 ms frames at 150-175+ FPS do not
                // flood bb_hitch.log on bb:Present.
                const u64 hi_thresh_ns =
                    pres_paced ? std::max<u64>(9'500'000ull, (base_period_ns * 16ull) / 10ull)
                               : std::max<u64>(20'000'000ull, (base_period_ns * 25ull) / 10ull);
                const u64 lo_thresh_ns = pres_paced ? ((active_period_ns * 6ull) / 10ull) : 0ull;
                const bool skip_transition = (cap_transition_skip > 0u);
                if (skip_transition) {
                    --cap_transition_skip;
                }
                if (!skip_transition && dt_ns < 2'000'000'000ull &&
                    (dt_ns >= hi_thresh_ns || dt_ns <= lo_thresh_ns))
                    [[unlikely]] {
                    const u64 wait_q_ns =
                        (prev_pres_end_ns != 0 && enter_ns > prev_pres_end_ns)
                            ? (enter_ns - prev_pres_end_ns)
                            : 0ull;
                    const u64 nvml_ns = BbStats::last_nvml_poll_ns.load(std::memory_order_relaxed);
                    const u64 nvml_dur_ns =
                        BbStats::last_nvml_poll_dur_ns.load(std::memory_order_relaxed);
                    const long long nvml_age_ms =
                        (nvml_ns != 0 && anchor_now_ns >= nvml_ns)
                            ? static_cast<long long>((anchor_now_ns - nvml_ns) / 1'000'000ull)
                            : -1ll;
                    const u64 main_dt_ns =
                        BbStats::last_main_frame_dt_ns.load(std::memory_order_relaxed);
                    const u64 gnm_dt_ns =
                        BbStats::last_gnm_flip_dt_ns.load(std::memory_order_relaxed);
                    const u64 sb_dt_ns =
                        BbStats::last_stageb_flip_dt_ns.load(std::memory_order_relaxed);
                    const u64 log_flush_ns = post_blit_pace ? flush_ns : prev_flush_ns;
                    const u64 log_pres_ns = post_blit_pace ? pres_ns : prev_pres_call_ns;
                    const double gpu_busy_ms =
                        double(BbStats::last_hw_gpu_busy_ns.load(std::memory_order_relaxed)) / 1e6;
                    const u32 pso_sub =
                        BbStats::shader_async_submitted.load(std::memory_order_relaxed);
                    const u32 pso_cmp =
                        BbStats::shader_async_completed.load(std::memory_order_relaxed);
                    const u64 pso_inflight = (pso_sub > pso_cmp) ? u64(pso_sub - pso_cmp) : 0ull;
                    const double d_img_mib = double(d_img_b) / (1024.0 * 1024.0);

                    BbHitchLog::PresentHitchMetrics pm{};
                    pm.dt_ms = double(dt_ns) / 1e6;
                    pm.wait_q_ms = double(wait_q_ns) / 1e6;
                    pm.w_sub_ms = double(wsub_ns) / 1e6;
                    pm.w_ren_ms = double(wren_ns) / 1e6;
                    pm.pace_ms = double(pace_ns) / 1e6;
                    pm.pace_over_ms = double(pace_over_ns) / 1e6;
                    pm.acq_ms = double(acq_ns) / 1e6;
                    pm.pres_ms = double(log_pres_ns) / 1e6;
                    pm.rec_ms = double(rec_ns) / 1e6;
                    pm.flush_ms = double(log_flush_ns) / 1e6;
                    pm.main_ms = double(main_dt_ns) / 1e6;
                    pm.gnm_ms = double(gnm_dt_ns) / 1e6;
                    pm.sb_ms = double(sb_dt_ns) / 1e6;
                    pm.gpu_busy_ms = gpu_busy_ms;
                    pm.pso_cnt = d_pso_cnt;
                    pm.spv_cnt = d_spv_cnt;
                    pm.gc_freed = d_gc_freed;
                    pm.tex_cnt = d_imgs;
                    pm.tex_mib = d_img_mib;
                    pm.csm_fallbacks = d_csm_f;
                    pm.focused = is_focused;
                    pm.loading = is_loading;
                    const auto cause = BbHitchLog::ClassifyPresentHitch(pm);
                    const std::string loc = BbGuestHooks::CurrentLocationLabel();
                    const u32 fnum = BbStats::frame_number.load(std::memory_order_relaxed);
                    BbHitchLog::RecordGameplayHitch(cause, pm.dt_ms, fnum, loc.c_str());

                    char csm_buf[96]{};
                    if (d_csm_b || d_csm_f || d_csm_i) {
                        std::snprintf(csm_buf, sizeof(csm_buf),
                                      " csm[B%llu F%llu I%llu(dg=%llu,sp=%llu) n=%llu]",
                                      static_cast<unsigned long long>(d_csm_b),
                                      static_cast<unsigned long long>(d_csm_f),
                                      static_cast<unsigned long long>(d_csm_i),
                                      static_cast<unsigned long long>(d_csm_dg),
                                      static_cast<unsigned long long>(d_csm_sp),
                                      static_cast<unsigned long long>(d_csm_n));
                    }
                    char bg_buf[96]{};
                    {
                        const int sys_c = BbStats::sensor_sys_cpu_pct.load(std::memory_order_relaxed);
                        const int proc_c = BbStats::sensor_proc_cpu_pct.load(std::memory_order_relaxed);
                        const int drv_g = BbStats::sensor_gpu_drv_util_pct.load(std::memory_order_relaxed);
                        const u32 vp_mb = BbStats::sensor_vram_proc_mb.load(std::memory_order_relaxed);
                        const u32 vs_mb = BbStats::sensor_vram_sys_mb.load(std::memory_order_relaxed);
                        const u32 rp_mb = BbStats::sensor_ram_proc_mb.load(std::memory_order_relaxed);
                        const u32 rs_mb = BbStats::sensor_ram_sys_mb.load(std::memory_order_relaxed);
                        int bpos = 0;
                        auto add_bg = [&](const char* fmt_s, auto... args) {
                            if (bpos == 0) {
                                bpos += std::snprintf(bg_buf, sizeof(bg_buf), " bg[");
                            } else if (bpos < int(sizeof(bg_buf)) - 2) {
                                bg_buf[bpos++] = ' ';
                                bg_buf[bpos] = '\0';
                            }
                            if (bpos < int(sizeof(bg_buf)) - 2) {
                                bpos += std::snprintf(bg_buf + bpos,
                                                      sizeof(bg_buf) - std::size_t(bpos), fmt_s,
                                                      args...);
                            }
                        };
                        if (sys_c >= 0 && proc_c >= 0) {
                            add_bg("cpu=%d%%(s%d%%)", std::max(0, sys_c - proc_c), sys_c);
                        } else if (sys_c >= 0) {
                            add_bg("scpu=%d%%", sys_c);
                        }
                        if (drv_g >= 0) {
                            add_bg("sgpu=%d%%", drv_g);
                        }
                        if (vp_mb > 0 && vs_mb > 0) {
                            const double bg_v = double(vs_mb > vp_mb ? (vs_mb - vp_mb) : 0u) / 1024.0;
                            add_bg("vram=%.1fG", bg_v);
                        }
                        if (rp_mb > 0 && rs_mb > 0) {
                            const double bg_r = double(rs_mb > rp_mb ? (rs_mb - rp_mb) : 0u) / 1024.0;
                            add_bg("ram=%.1fG", bg_r);
                        }
                        if (bpos > 0 && bpos < int(sizeof(bg_buf)) - 1) {
                            bg_buf[bpos++] = ']';
                            bg_buf[bpos] = '\0';
                        }
                    }
                    char prev_buf[64]{};
                    pres_dt_ring.Format(prev_buf, sizeof(prev_buf));
                    BbStats::LogHitch(
                        "[BB-HITCH][PRESENT] cause=%s frame=%u dt=%.2f ms loc=\"%s\"%s "
                        "(%s=%.2f %s=%.2f wait_q=%.2f | w_sub=%.2f w_ren=%.2f gpu_busy=%.2f "
                        "pace=%.2f [over=+%.2f] acq=%.2f rec=%.2f | q=%u cush=%.2f | "
                        "gc=%llu pso_in=%llu tex=%llu[%.1fM] | pipe[main=%.2f gnm=%.2f sb=%.2f] "
                        "nvml=%lldms[%.2fms]%s%s)\n",
                        BbHitchLog::CauseName(cause), fnum, pm.dt_ms, loc.c_str(), prev_buf,
                        post_blit_pace ? "flush" : "prev_flush", pm.flush_ms,
                        post_blit_pace ? "pres" : "prev_pres", pm.pres_ms, pm.wait_q_ms,
                        pm.w_sub_ms, pm.w_ren_ms, gpu_busy_ms, pm.pace_ms, pm.pace_over_ms,
                        pm.acq_ms, pm.rec_ms, queued_before, double(cushion_before_ns) / 1e6,
                        static_cast<unsigned long long>(d_gc_freed),
                        static_cast<unsigned long long>(pso_inflight),
                        static_cast<unsigned long long>(d_imgs), d_img_mib, pm.main_ms, pm.gnm_ms,
                        pm.sb_ms, nvml_age_ms, double(nvml_dur_ns) / 1e6, bg_buf, csm_buf);
                }
                pres_dt_ring.Push(float(double(dt_ns) / 1e6));
                if (dt_ns < 200'000'000ull) {
                    const u64 clamp_lo = active_period_ns > 0 ? active_period_ns : 1'000'000ull;
                    const double clamped_dt =
                        double(std::clamp<u64>(dt_ns, clamp_lo, 50'000'000ull));
                    pres_dt_ema_ns = pres_dt_ema_ns * 0.94 + clamped_dt * 0.06;
                }
            }
        }
        prev_rec_end_ns = rec_t1;
    }
    prev_flush_ns = flush_ns;
    prev_pres_call_ns = pres_ns;
    prev_pres_end_ns = pres_t1;
    if (ll_present_id != 0) {
        LowLatency::PollTimingsIfDue();
    }
    if (last) {
        BbGameMenu::Poll();
    }
    return true;
}

} // namespace Vulkan

extern "C" float bbgpu_frame_aspect(void) {
    return Vulkan::shown_aspect.load(std::memory_order_relaxed);
}

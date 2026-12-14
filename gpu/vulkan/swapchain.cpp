// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan/swapchain.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

#include "bbport_settings.h"
#include "core/emulator_settings.h"
#include "render/vk_breadcrumbs.h"
#include "sdl_window.h"
#include "vulkan/instance.h"
#include "vulkan/low_latency.h"
#include "vulkan/platform.h"

namespace Vulkan {

namespace {

/// Rec.2020 with the PQ curve: what HDR games output. Other HDR spaces would need conversions.
constexpr vk::SurfaceFormatKHR HdrFormat{
    .format = vk::Format::eA2B10G10R10UnormPack32,
    .colorSpace = vk::ColorSpaceKHR::eHdr10St2084EXT,
};

vk::PresentModeKHR RequestedPresentMode() {
    const auto& s = BbSettings::Get();
    if (s.vsync_mode_chosen.load(std::memory_order_relaxed) ||
        s.swapchain_generation.load(std::memory_order_relaxed) != 0) {
        switch (s.vsync_mode.load(std::memory_order_relaxed)) {
        case BbSettings::VsyncOn:
            return vk::PresentModeKHR::eFifo;
        case BbSettings::VsyncOff:
            return vk::PresentModeKHR::eImmediate;
        default:
            return vk::PresentModeKHR::eMailbox;
        }
    }
    const auto name = EmulatorSettings.GetPresentMode();
    if (name == "Fifo") {
        return vk::PresentModeKHR::eFifo;
    }
    if (name == "Immediate") {
        return vk::PresentModeKHR::eImmediate;
    }
    if (name != "Mailbox") {
        LOG_ERROR(Render_Vulkan, "Unknown present mode {}, using Mailbox", name);
    }
    return vk::PresentModeKHR::eMailbox;
}

} // namespace

Swapchain::Swapchain(const Instance& instance_, const Frontend::WindowSDL& window)
    : instance{instance_}, surface{CreateSurface(instance.GetInstance(), window)} {
    ChooseFormat();
    use_hdr = supports_hdr && BbSettings::Get().hdr_output.load(std::memory_order_relaxed);
    ChoosePresentMode();
    Create(u32(window.GetWidth()), u32(window.GetHeight()));
}

Swapchain::~Swapchain() {
    LowLatency::DetachSwapchain();
    DestroyResources();
    if (swapchain) {
        instance.GetDevice().destroySwapchainKHR(swapchain);
    }
    instance.GetInstance().destroySurfaceKHR(surface);
}

void Swapchain::ChooseFormat() {
    const auto formats =
        Check<"query surface formats">(instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface));
    supports_hdr = std::ranges::contains(formats, HdrFormat);
    std::printf("Swapchain: HDR10 (A2B10G10R10 + ST.2084 PQ) %s by surface\n",
                supports_hdr ? "supported" : "not advertised");
    // A single undefined format: the surface takes any.
    if (formats.size() == 1 && formats[0].format == vk::Format::eUndefined) {
        sdr_format = {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
        return;
    }
    const auto it = std::ranges::find_if(formats, [](const vk::SurfaceFormatKHR& f) {
        return f.format == vk::Format::eR8G8B8A8Unorm || f.format == vk::Format::eB8G8R8A8Unorm;
    });
    ASSERT_MSG(it != formats.end(), "the surface has no RGBA8 or BGRA8 format");
    sdr_format = *it;
}

void Swapchain::ChoosePresentMode() {
    const auto [result, modes] = instance.GetPhysicalDevice().getSurfacePresentModesKHR(surface);
    present_mode = RequestedPresentMode();
    if (result != vk::Result::eSuccess || !std::ranges::contains(modes, present_mode)) {
        // FIFO is always there.
        LOG_WARNING(Render_Vulkan, "Present mode {} is not supported, using Fifo",
                    vk::to_string(present_mode));
        present_mode = vk::PresentModeKHR::eFifo;
    }
}

void Swapchain::QuerySurface() {
    const auto caps = Check<"query surface capabilities">(
        instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface));
    extent = caps.currentExtent;
    if (extent.width == std::numeric_limits<u32>::max()) {
        // The surface takes the swapchain's size.
        extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    // One image more than the minimum: one to draw into while the others are shown.
    image_count = caps.minImageCount + 1;
#ifdef __linux__
    if ((present_mode == vk::PresentModeKHR::eMailbox ||
         present_mode == vk::PresentModeKHR::eImmediate) &&
        !instance.IsLowVramDevice()) {
        // On high-refresh Linux Wayland/XWayland compositors (e.g. 170 Hz Mailbox when FPS == Hz),
        // 3 images (1 scanout + 1 queued flip + 1 draw) can transiently starve vkAcquireNextImageKHR
        // across scanout boundaries, causing 1-refresh jitter spikes. Request 5 images when allowed.
        // Kept off on Windows (where NVIDIA Vulkan WSI layers over DXGI Flip Model with native
        // MaxFrameLatency=3, so 5 images oversubscribes the flip queue & stalls vkQueuePresentKHR)
        // and on <= 4.5 GiB GPUs to save scanout VRAM.
        image_count = std::max(image_count, 5u);
    }
#else
    if ((BbSettings::EffectiveFrameGen() != BbSettings::FrameGenOff ||
         present_mode == vk::PresentModeKHR::eFifo ||
         present_mode == vk::PresentModeKHR::eFifoRelaxed) &&
        !instance.IsLowVramDevice()) {
        // On Windows DXGI Flip Model (especially AMD Adrenalin where Mailbox is unsupported and
        // falls back to FIFO), 3 swapchain images can starve vkAcquireNextImageKHR when DWM holds
        // one buffer in composition alongside scanout + queued blit. 4 images matches DXGI
        // MaxFrameLatency=3 (1 front + 3 back) without oversubscribing the flip queue.
        image_count = std::max(image_count, 4u);
    }
#endif
    if (caps.maxImageCount > 0) {
        image_count = std::min(image_count, caps.maxImageCount);
    }
    transform = caps.supportedTransforms & vk::SurfaceTransformFlagBitsKHR::eIdentity
                    ? vk::SurfaceTransformFlagBitsKHR::eIdentity
                    : caps.currentTransform;
    composite_alpha = caps.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque
                          ? vk::CompositeAlphaFlagBitsKHR::eOpaque
                          : vk::CompositeAlphaFlagBitsKHR::eInherit;
}

void Swapchain::Create(u32 width_, u32 height_) {
    width = width_;
    height = height_;
    needs_recreation = false;

    // A minimised window has a 0x0 surface (issue #31) and no swapchain can have that extent:
    // the old one stays (presents are skipped) until the window is back.
    QuerySurface();
    zero_extent = extent.width == 0 || extent.height == 0;
    if (zero_extent) {
        needs_recreation = true;
        return;
    }

    // The old swapchain is retired through oldSwapchain, not destroyed first: NVIDIA's Wayland
    // WSI keeps a tearing controller per swapchain and rejected a fresh one on the same surface
    // ("Surface already has a tearing controller", SurfaceLost).
    LowLatency::DetachSwapchain();
    DestroyResources();
    const vk::Device device = instance.GetDevice();
    const std::array families = {instance.GetGraphicsQueueFamilyIndex(),
                                 instance.GetPresentQueueFamilyIndex()};
    const bool exclusive = families[0] == families[1];
    const auto format = use_hdr ? HdrFormat : sdr_format;
    const vk::SwapchainKHR old = swapchain;
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    const vk::SwapchainLatencyCreateInfoNV latency_create_info{
        .latencyModeEnable = vk::True,
    };
#endif
    vk::SwapchainCreateInfoKHR create_info{
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment |
                      vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .imageSharingMode = exclusive ? vk::SharingMode::eExclusive : vk::SharingMode::eConcurrent,
        .queueFamilyIndexCount = exclusive ? 1u : 2u,
        .pQueueFamilyIndices = families.data(),
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = present_mode,
        .clipped = true,
        .oldSwapchain = old,
    };
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (instance.IsLowLatency2Supported()) {
        create_info.pNext = &latency_create_info;
    }
#endif
    auto created = device.createSwapchainKHR(create_info);
    if (created.result != vk::Result::eSuccess &&
        (create_info.pNext != nullptr ||
         create_info.imageSharingMode == vk::SharingMode::eConcurrent)) {
        // Defensive fallback for hybrid-GPU laptops and drivers rejecting VK_NV_low_latency2
        // swapchain pNext or concurrent queue-family sharing with ErrorOutOfDeviceMemory (#465).
        std::printf("Swapchain: createSwapchainKHR failed (%s); retrying exclusive without pNext\n",
                    vk::to_string(created.result).c_str());
        create_info.pNext = nullptr;
        create_info.imageSharingMode = vk::SharingMode::eExclusive;
        create_info.queueFamilyIndexCount = 1u;
        created = device.createSwapchainKHR(create_info);
    }
    swapchain = Check<"create swapchain">(created);
    if (old) {
        device.destroySwapchainKHR(old);
    }
    LowLatency::AttachSwapchain(swapchain);
    if (use_hdr && instance.IsHdrMetadataSupported()) {
        const auto& s = BbSettings::Get();
        UpdateHdrMetadata(s.hdr_peak_nits.load(std::memory_order_relaxed),
                          s.hdr_paper_white.load(std::memory_order_relaxed));
    }

    images = Check<"get swapchain images">(device.getSwapchainImagesKHR(swapchain));
    const u32 requested_images = image_count;
    image_count = u32(images.size());
    std::printf("Swapchain: %ux%u, %s, %u images (requested %u), HDR=%d\n", extent.width,
                extent.height, vk::to_string(present_mode).c_str(), image_count, requested_images,
                use_hdr ? 1 : 0);
    views.resize(image_count);
    const u32 acquire_count = std::max(image_count, 8u);
    acquired.resize(acquire_count);
    acquired_submit_ticks.assign(acquire_count, 0);
    present_ready.resize(image_count);
    image_submit_ticks.assign(image_count, 0);
    for (u32 i = 0; i < image_count; ++i) {
        views[i] = Check<"create swapchain view">(device.createImageView({
            .image = images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = format.format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        present_ready[i] = Check<"create swapchain semaphore">(device.createSemaphore({}));
        SetObjectName(device, images[i], "swapchain image {}", i);
        SetObjectName(device, views[i], "swapchain view {}", i);
        SetObjectName(device, present_ready[i], "swapchain present ready {}", i);
    }
    for (u32 i = 0; i < acquire_count; ++i) {
        acquired[i] = Check<"create swapchain semaphore">(device.createSemaphore({}));
        SetObjectName(device, acquired[i], "swapchain acquired {}", i);
    }
    acquire_fence = Check<"create swapchain acquire fence">(device.createFence({}));
    SetObjectName(device, acquire_fence, "swapchain acquire fence");
    frame_index = 0;
}

void Swapchain::DestroyResources() {
    const vk::Device device = instance.GetDevice();
    // The semaphores and views may still be in use by the last presents.
    if (const auto result = device.waitIdle(); result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Device idle wait before swapchain changes: {}",
                    vk::to_string(result));
    }
    for (const auto view : views) {
        device.destroyImageView(view);
    }
    for (const auto semaphore : acquired) {
        device.destroySemaphore(semaphore);
    }
    for (const auto semaphore : present_ready) {
        device.destroySemaphore(semaphore);
    }
    if (acquire_fence) {
        device.destroyFence(acquire_fence);
        acquire_fence = vk::Fence{};
    }
    views.clear();
    acquired.clear();
    acquired_submit_ticks.clear();
    present_ready.clear();
    image_submit_ticks.clear();
}

void Swapchain::Recreate(u32 width_, u32 height_) {
    ChoosePresentMode();
    LOG_DEBUG(Render_Vulkan, "Recreating the swapchain: {}x{}, HDR {}, present {}", width_,
              height_, use_hdr, vk::to_string(present_mode));
    Create(width_, height_);
}

void Swapchain::SetHDR(bool hdr) {
    if (use_hdr == hdr) {
        return;
    }
    use_hdr = hdr;
    Recreate(width, height);
}

void Swapchain::UpdateHdrMetadata(float peak_nits, float paper_white) {
    if (!use_hdr || !swapchain || !instance.IsHdrMetadataSupported()) {
        return;
    }
    const float safe_peak = std::clamp(peak_nits, 300.0f, 4000.0f);
    const float safe_paper = std::clamp(paper_white, 80.0f, 500.0f);
    const vk::HdrMetadataEXT meta{
        .displayPrimaryRed = {0.708f, 0.292f},
        .displayPrimaryGreen = {0.170f, 0.797f},
        .displayPrimaryBlue = {0.131f, 0.046f},
        .whitePoint = {0.3127f, 0.3290f},
        .maxLuminance = safe_peak,
        .minLuminance = 0.005f,
        .maxContentLightLevel = safe_peak,
        .maxFrameAverageLightLevel = safe_paper,
    };
    instance.GetDevice().setHdrMetadataEXT(swapchain, meta);
}

bool Swapchain::AcquireNextImage() {
    const vk::Device device = instance.GetDevice();
    // On Linux (Wayland Mailbox), wait on acquire_fence so present_ready[image_index] is never
    // rebound while the WSI thread is still waiting on it (VUID-vkQueueSubmit-pSignalSemaphores-00067
    // circular deadlock on shared graphics queue). On Windows, passing a fence to
    // vkAcquireNextImageKHR and blocking synchronously on vkWaitForFences stalls AMD WDDM/DXGI
    // for 8-16 ms (~1 full GPU frame) across 60/90/120 FPS FIFO and Immediate; rely on
    // acquired[frame_index] + PendingAcquireTick/PendingImageTick instead (override via
    // BB_ACQUIRE_FENCE=0/1).
    static const bool use_acquire_fence = [] {
        if (const char* env = std::getenv("BB_ACQUIRE_FENCE"); env && env[0] != '\0') {
            return env[0] != '0';
        }
#ifdef __linux__
        return true;
#else
        return false;
#endif
    }();
    const vk::Fence fence = use_acquire_fence ? acquire_fence : vk::Fence{};
    const vk::Result result = device.acquireNextImageKHR(
        swapchain, std::numeric_limits<u64>::max(), acquired[frame_index], fence, &image_index);
    switch (result) {
    case vk::Result::eSuccess: {
        if (!use_acquire_fence) {
            break;
        }
        u32 waited_sec = 0;
        for (;;) {
            const vk::Result wait_res =
                device.waitForFences(acquire_fence, vk::True, 1'000'000'000ull);
            if (wait_res == vk::Result::eSuccess) {
                break;
            }
            if (wait_res == vk::Result::eTimeout) {
                ++waited_sec;
                if (waited_sec == 2u || waited_sec == 10u) {
                    LOG_WARNING(Render_Vulkan,
                                "Swapchain acquire fence pending for {} s (image={}, slot={})",
                                waited_sec, image_index, frame_index);
                }
                continue;
            }
            if (wait_res == vk::Result::eErrorDeviceLost) {
                Breadcrumbs::ReportDeviceLost("waiting for swapchain acquire");
            }
            Check<"wait for swapchain acquire fence">(wait_res);
        }
        Check<"reset swapchain acquire fence">(device.resetFences(acquire_fence));
        break;
    }
    case vk::Result::eSuboptimalKHR:
        // VK_SUBOPTIMAL_KHR still acquired an image and queued a signal on acquire_fence and
        // acquired[frame_index]; drain acquire_fence before DestroyResources tears them down.
        if (use_acquire_fence &&
            device.waitForFences(acquire_fence, vk::True, 200'000'000ull) == vk::Result::eSuccess) {
            (void)device.resetFences(acquire_fence);
        }
        needs_recreation = true;
        break;
    case vk::Result::eErrorSurfaceLostKHR:
    case vk::Result::eErrorOutOfDateKHR:
    case vk::Result::eErrorUnknown:
        needs_recreation = true;
        break;
    default:
        Check<"acquire a swapchain image">(result);
    }
    return !needs_recreation;
}

bool Swapchain::Present() {
    const vk::PresentInfoKHR info{
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_ready[image_index],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };
    const vk::Result result = instance.GetPresentQueue().presentKHR(info);
    if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR) {
        needs_recreation = true;
    } else {
        Check<"present">(result);
    }
    frame_index = (frame_index + 1) % u32(acquired.size());
    return !needs_recreation;
}

} // namespace Vulkan

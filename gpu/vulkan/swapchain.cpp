// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan/swapchain.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "bbport_frame_rate.h"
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
    Create(u32(window.GetWidth()), u32(window.GetHeight()), /*submit_mutex_held=*/false);
}

Swapchain::~Swapchain() {
    LowLatency::DetachSwapchain();
    DestroyResources(/*submit_mutex_held=*/false);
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
    constexpr vk::PresentModeKHR kFifoLatestReady = static_cast<vk::PresentModeKHR>(1000361000);
    const auto [result, modes] = instance.GetPhysicalDevice().getSurfacePresentModesKHR(surface);
    present_mode = RequestedPresentMode();
    if (result != vk::Result::eSuccess || !std::ranges::contains(modes, present_mode)) {
        if (result == vk::Result::eSuccess && present_mode == vk::PresentModeKHR::eMailbox &&
            instance.IsPresentModeFifoLatestReadySupported() &&
            std::ranges::contains(modes, kFifoLatestReady)) {
            std::printf(
                "Swapchain: Mailbox not advertised; using VK_KHR_present_mode_fifo_latest_ready\n");
            present_mode = kFifoLatestReady;
        } else {
            // FIFO is always there.
            LOG_WARNING(Render_Vulkan, "Present mode {} is not supported, using Fifo",
                        vk::to_string(present_mode));
            present_mode = vk::PresentModeKHR::eFifo;
        }
    }
    fifo_present_mode.store(present_mode == vk::PresentModeKHR::eFifo ||
                                present_mode == vk::PresentModeKHR::eFifoRelaxed,
                            std::memory_order_relaxed);
}

bool Swapchain::SurfaceSizeChanged() const {
    const auto [res, caps] = instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface);
    if (res != vk::Result::eSuccess) {
        return true;
    }
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) {
        // Minimized window: skip rebuild storm until restored.
        return false;
    }
    if (caps.currentExtent.width == std::numeric_limits<u32>::max()) {
        return false;
    }
    return caps.currentExtent != extent;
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
    constexpr vk::PresentModeKHR kFifoLatestReady = static_cast<vk::PresentModeKHR>(1000361000);
    image_count = caps.minImageCount + 1;
#ifdef __linux__
    if ((present_mode == vk::PresentModeKHR::eMailbox ||
         present_mode == kFifoLatestReady ||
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
         present_mode == vk::PresentModeKHR::eMailbox ||
         present_mode == kFifoLatestReady ||
         present_mode == vk::PresentModeKHR::eFifo ||
         present_mode == vk::PresentModeKHR::eFifoRelaxed) &&
        !instance.IsLowVramDevice()) {
        // On Windows DXGI Flip Model (both Mailbox and FIFO), 3 swapchain images can starve
        // vkAcquireNextImageKHR for 4-12 ms when DWM/scanout holds a front buffer alongside a
        // queued present (especially under high-refresh Mailbox or VK_EXT_present_timing).
        // 4 images matches DXGI MaxFrameLatency=3 (1 front + 3 back) without oversubscribing.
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

void Swapchain::Create(u32 width_, u32 height_, bool submit_mutex_held) {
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
    DestroyResources(submit_mutex_held);
    const vk::Device device = instance.GetDevice();
    active_present_queue = instance.GetGraphicsQueue();
    active_present_family = instance.GetGraphicsQueueFamilyIndex();
    active_present_uses_graphics_queue = true;
    active_present_shared_mutex = nullptr;
    const char* present_queue_tag = "shared-gfx";
    if (instance.HasDedicatedPresentGraphicsQueue()) {
        active_present_queue = instance.GetPresentQueue();
        active_present_family = instance.GetGraphicsQueueFamilyIndex();
        active_present_uses_graphics_queue = false;
        present_queue_tag = "own-gfx-q1";
    } else if (instance.GetPresentCandidateQueue() &&
               instance.GetPresentCandidateFamilyIndex() != Instance::NoFamily) {
        const auto [sup_res, supported] = instance.GetPhysicalDevice().getSurfaceSupportKHR(
            instance.GetPresentCandidateFamilyIndex(), surface);
        if (sup_res == vk::Result::eSuccess && supported == vk::True) {
            active_present_queue = instance.GetPresentCandidateQueue();
            active_present_family = instance.GetPresentCandidateFamilyIndex();
            active_present_uses_graphics_queue = false;
            active_present_shared_mutex = instance.IsPresentCandidateSharedWithReadback()
                                              ? &instance.GetSharedComputeQueueMutex()
                                              : nullptr;
            present_queue_tag =
                active_present_shared_mutex ? "own-comp-shared-rb" : "own-comp";
        }
    }
    active_present_queue_tag = present_queue_tag;
    const std::array families = {instance.GetGraphicsQueueFamilyIndex(), active_present_family};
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
    present_timing_active = false;
    google_display_timing_active = false;
    pt_same_clock_as_host = false;
    pt_stage_queries = 0;
    pt_time_domain_id = 0;
    pt_refresh_duration_ns = 0;
    pt_time_domain = -1;
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    bool want_present_timing = false;
    if (!pt_stall_guard.Tripped() && instance.IsPresentTimingSupported() &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceSurfaceCapabilities2KHR) {
        VkPresentTimingSurfaceCapabilitiesEXT pt_caps{};
        pt_caps.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT;
        VkSurfaceCapabilitiesPresentId2KHR id2_caps{};
        id2_caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR;
        id2_caps.pNext = &pt_caps;
        VkSurfaceCapabilities2KHR surf_caps2{};
        surf_caps2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
        surf_caps2.pNext = &id2_caps;
        VkPhysicalDeviceSurfaceInfo2KHR surf_info{};
        surf_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
        surf_info.surface = static_cast<VkSurfaceKHR>(surface);
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceSurfaceCapabilities2KHR(
                static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice()), &surf_info,
                &surf_caps2) == VK_SUCCESS &&
            id2_caps.presentId2Supported && pt_caps.presentTimingSupported &&
            pt_caps.presentStageQueries != 0) {
            want_present_timing = true;
            pt_stage_queries = pt_caps.presentStageQueries;
            create_info.flags |= vk::SwapchainCreateFlagsKHR(
                VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR |
                VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT);
        }
    }
#endif
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (instance.IsLowLatency2Supported()) {
        create_info.pNext = &latency_create_info;
    }
#endif
#if defined(_WIN32) && defined(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME)
    VkSurfaceFullScreenExclusiveInfoEXT fse_info{};
    if (instance.IsFullScreenExclusiveSupported()) {
        fse_info.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
        fse_info.pNext = const_cast<void*>(create_info.pNext);
        fse_info.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
        create_info.pNext = &fse_info;
    }
#endif
    auto created = device.createSwapchainKHR(create_info);
    if (created.result != vk::Result::eSuccess &&
        (create_info.pNext != nullptr ||
         create_info.imageSharingMode == vk::SharingMode::eConcurrent ||
         bool(create_info.flags))) {
        // Defensive fallback for hybrid-GPU laptops and drivers rejecting VK_NV_low_latency2
        // swapchain pNext, VK_EXT_present_timing flags, or concurrent queue-family sharing (#465).
        std::printf("Swapchain: createSwapchainKHR failed (%s); retrying exclusive without pNext/flags\n",
                    vk::to_string(created.result).c_str());
        create_info.pNext = nullptr;
        create_info.flags = {};
        create_info.imageSharingMode = vk::SharingMode::eExclusive;
        create_info.queueFamilyIndexCount = 1u;
        if (!exclusive) {
            // Fell back from concurrent cross-family sharing to exclusive graphics-family images:
            // present must stay on graphics_queue under Scheduler::submit_mutex.
            active_present_queue = instance.GetGraphicsQueue();
            active_present_family = instance.GetGraphicsQueueFamilyIndex();
            active_present_uses_graphics_queue = true;
            active_present_shared_mutex = nullptr;
            present_queue_tag = "shared-gfx-fb";
        }
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
        want_present_timing = false;
        pt_stage_queries = 0;
#endif
        created = device.createSwapchainKHR(create_info);
    }
    swapchain = Check<"create swapchain">(created);
    if (old) {
        device.destroySwapchainKHR(old);
    }
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    if (want_present_timing &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkSetSwapchainPresentTimingQueueSizeEXT &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSwapchainTimeDomainPropertiesEXT &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSwapchainTimingPropertiesEXT &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPastPresentationTimingEXT) {
        const VkDevice vk_dev = static_cast<VkDevice>(device);
        const VkSwapchainKHR vk_sc = static_cast<VkSwapchainKHR>(swapchain);
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkSetSwapchainPresentTimingQueueSizeEXT(vk_dev, vk_sc,
                                                                                  64u) ==
            VK_SUCCESS) {
            std::array<VkTimeDomainKHR, 16> domains{};
            std::array<uint64_t, 16> domain_ids{};
            VkSwapchainTimeDomainPropertiesEXT td_props{};
            td_props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT;
            td_props.timeDomainCount = u32(domains.size());
            td_props.pTimeDomains = domains.data();
            td_props.pTimeDomainIds = domain_ids.data();
            uint64_t td_counter = 0;
            const VkResult td_res =
                VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSwapchainTimeDomainPropertiesEXT(
                    vk_dev, vk_sc, &td_props, &td_counter);
            if ((td_res == VK_SUCCESS || td_res == VK_INCOMPLETE) && td_props.timeDomainCount > 0) {
                const u32 n_td = std::min<u32>(td_props.timeDomainCount, u32(domains.size()));
                u32 best = 0;
                auto rank_domain = [](VkTimeDomainKHR d) -> int {
#ifdef _WIN32
                    if (d == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) return 100;
#else
                    if (d == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) return 100;
                    if (d == VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR) return 80;
#endif
                    if (d == VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT) return 60;
                    if (d == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT) return 50;
                    return 10;
                };
                for (u32 i = 1; i < n_td; ++i) {
                    if (rank_domain(domains[i]) > rank_domain(domains[best])) {
                        best = i;
                    }
                }
                pt_time_domain = int(domains[best]);
                pt_time_domain_id = domain_ids[best];
#ifdef _WIN32
                pt_same_clock_as_host =
                    (domains[best] == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR);
#else
                pt_same_clock_as_host = (domains[best] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR);
#endif
                VkSwapchainTimingPropertiesEXT t_props{};
                t_props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT;
                uint64_t t_counter = 0;
                if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetSwapchainTimingPropertiesEXT(
                        vk_dev, vk_sc, &t_props, &t_counter) == VK_SUCCESS) {
                    pt_refresh_duration_ns = t_props.refreshDuration;
                }
                present_timing_active = true;
                pt_next_present_id = 0;
                const double refresh_ms = double(pt_refresh_duration_ns) / 1e6;
                const double refresh_hz =
                    pt_refresh_duration_ns > 0 ? (1e9 / double(pt_refresh_duration_ns)) : 0.0;
                std::printf(
                    "Swapchain: VK_EXT_present_timing ready (stages=0x%x, refresh=%.3f ms / %.2f Hz, "
                    "domain=%d, host_clock=%d)\n",
                    pt_stage_queries, refresh_ms, refresh_hz, pt_time_domain,
                    pt_same_clock_as_host ? 1 : 0);
            }
        }
    }
#endif
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    if (!present_timing_active && instance.IsGoogleDisplayTimingSupported() &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetRefreshCycleDurationGOOGLE &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPastPresentationTimingGOOGLE) {
        VkRefreshCycleDurationGOOGLE rc{};
        if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetRefreshCycleDurationGOOGLE(
                static_cast<VkDevice>(device), static_cast<VkSwapchainKHR>(swapchain), &rc) ==
                VK_SUCCESS &&
            rc.refreshDuration > 0) {
            google_display_timing_active = true;
            pt_refresh_duration_ns = rc.refreshDuration;
            pt_same_clock_as_host = true;
            gdt_next_present_id = 0;
            std::printf("Swapchain: VK_GOOGLE_display_timing ready (refresh=%.3f ms / %.2f Hz)\n",
                        double(pt_refresh_duration_ns) / 1e6,
                        1e9 / double(pt_refresh_duration_ns));
        }
    }
#endif
    LowLatency::AttachSwapchain(swapchain);
    if (use_hdr && instance.IsHdrMetadataSupported()) {
        const auto& s = BbSettings::Get();
        UpdateHdrMetadata(s.hdr_peak_nits.load(std::memory_order_relaxed),
                          s.hdr_paper_white.load(std::memory_order_relaxed));
    }

    images = Check<"get swapchain images">(device.getSwapchainImagesKHR(swapchain));
    const u32 requested_images = image_count;
    image_count = u32(images.size());
    std::printf("Swapchain: %ux%u, %s, %u images (requested %u), HDR=%d, presentQ=fam%u(%s)\n",
                extent.width, extent.height, vk::to_string(present_mode).c_str(), image_count,
                requested_images, use_hdr ? 1 : 0, active_present_family, present_queue_tag);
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

void Swapchain::DestroyResources(bool submit_mutex_held) {
    const vk::Device device = instance.GetDevice();
    // The semaphores and views may still be in use by the last presents. Synchronize all device
    // queues (graphics + async compute + readback) around vkDeviceWaitIdle.
    if (const auto result = instance.WaitDeviceIdle(submit_mutex_held);
        result != vk::Result::eSuccess) {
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
    // All Presenter::Recreate / SetHDR callers hold Scheduler::submit_mutex.
    Create(width_, height_, /*submit_mutex_held=*/true);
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

bool Swapchain::AcquireNextImage(AcquireTimings* out_timings) {
    const vk::Device device = instance.GetDevice();
    // Rely on acquired[frame_index] + PendingAcquireTick/PendingImageTick + per-image
    // present_ready[image_index] (5 swapchain images) instead of blocking synchronously on
    // vkWaitForFences(acquire_fence) after vkAcquireNextImageKHR. On Windows this avoids 8-16 ms
    // AMD WDDM/DXGI stalls; on Linux/NVIDIA uncapped Wayland Mailbox, blocking on acquire_fence
    // hits libnvidia-glcore's 10 ms poll() timeout (AcqMax=10.05 ms, pulling 1% low from 357 FPS
    // down to 81 FPS). Verified 0 VUID / 0 SYNC-HAZARD across 7,205 frames with BB_VK_VALIDATION=1
    // on shared-gfx. Keep BB_ACQUIRE_FENCE=1 as an opt-in override for legacy WSI workarounds.
    static const bool use_acquire_fence = [] {
        if (const char* env = std::getenv("BB_ACQUIRE_FENCE"); env && env[0] != '\0') {
            return env[0] != '0';
        }
        return false;
    }();
    const vk::Fence fence = use_acquire_fence ? acquire_fence : vk::Fence{};
    constexpr u64 kAcquireTimeoutNs = 100'000'000ull; // 100 ms: never freeze on blanked/minimized display
    const u64 khr_t0 = out_timings ? BbFrameRate::NowMonotonicNs() : 0ull;
    vk::Result result{};
    {
        LowLatency::ScopedSwapchainAccess swapchain_lock;
        result = device.acquireNextImageKHR(swapchain, kAcquireTimeoutNs, acquired[frame_index],
                                            fence, &image_index);
    }
    const u64 khr_t1 = out_timings ? BbFrameRate::NowMonotonicNs() : 0ull;
    if (out_timings && khr_t1 > khr_t0) {
        out_timings->acquire_khr_ns += (khr_t1 - khr_t0);
    }
    switch (result) {
    case vk::Result::eSuccess:
    case vk::Result::eSuboptimalKHR: {
        if (use_acquire_fence) {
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
            if (out_timings) {
                const u64 fence_t1 = BbFrameRate::NowMonotonicNs();
                if (fence_t1 > khr_t1) {
                    out_timings->acquire_fence_ns += (fence_t1 - khr_t1);
                }
            }
        }
        // Only trigger recreation on VK_SUBOPTIMAL_KHR when the surface extent actually changed:
        // avoids per-frame vkDeviceWaitIdle rebuild storms after Windows Borderless Alt-Tab.
        if (result == vk::Result::eSuboptimalKHR && SurfaceSizeChanged()) {
            needs_recreation = true;
        }
        break;
    }
    case vk::Result::eTimeout:
    case vk::Result::eNotReady:
        // Compositor/display paused or minimized: skip this present cleanly without recreating.
        return false;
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

bool Swapchain::Present(u64* out_timing_present_id, bool request_timing,
                        u64 desired_present_time_ns) {
    if (out_timing_present_id) {
        *out_timing_present_id = 0;
    }
    vk::PresentInfoKHR info{
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_ready[image_index],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    u32 gdt_pid = 0;
    VkPresentTimeGOOGLE gdt_time{};
    VkPresentTimesInfoGOOGLE gdt_times{};
    if (google_display_timing_active && (request_timing || desired_present_time_ns != 0)) {
        gdt_pid = ++gdt_next_present_id;
        if (gdt_pid == 0) {
            gdt_pid = ++gdt_next_present_id;
        }
        gdt_time.presentID = gdt_pid;
        gdt_time.desiredPresentTime = desired_present_time_ns;
        gdt_times.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
        gdt_times.pNext = nullptr;
        gdt_times.swapchainCount = 1;
        gdt_times.pTimes = &gdt_time;
        info.pNext = &gdt_times;
    }
#else
    (void)desired_present_time_ns;
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    u64 timing_pid = 0;
    VkPresentId2KHR pid2{};
    VkPresentTimingInfoEXT timing_entry{};
    VkPresentTimingsInfoEXT timings_info{};
    if (request_timing && present_timing_active && !pt_stall_guard.Tripped() &&
        pt_stage_queries != 0) {
        timing_pid = ++pt_next_present_id;
        pid2.sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR;
        pid2.swapchainCount = 1;
        pid2.pPresentIds = &timing_pid;

        timing_entry.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT;
        timing_entry.flags = 0;
        timing_entry.targetTime = 0;
        timing_entry.timeDomainId = pt_time_domain_id;
        timing_entry.presentStageQueries = pt_stage_queries;
        timing_entry.targetTimeDomainPresentStage = 0;

        timings_info.sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT;
        timings_info.pNext = &pid2;
        timings_info.swapchainCount = 1;
        timings_info.pTimingInfos = &timing_entry;

        info.pNext = &timings_info;
    }
#else
    (void)request_timing;
#endif
    const vk::Queue pres_q =
        active_present_queue ? active_present_queue : instance.GetPresentQueue();
    auto submit_present = [&]() -> vk::Result {
        LowLatency::ScopedSwapchainAccess swapchain_lock;
        if (active_present_shared_mutex) {
            std::scoped_lock lk{*active_present_shared_mutex};
            return pres_q.presentKHR(info);
        }
        return pres_q.presentKHR(info);
    };
    vk::Result result = submit_present();
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    if (result == vk::Result(VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT) && info.pNext != nullptr) {
        // Queue filled transiently (e.g. compositor pause): retry without timing metadata so we
        // never abort presentation.
        info.pNext = nullptr;
        timing_pid = 0;
        result = submit_present();
    }
    if (out_timing_present_id && timing_pid != 0 &&
        (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR)) {
        *out_timing_present_id = timing_pid;
    }
#endif
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    if (out_timing_present_id && *out_timing_present_id == 0 && gdt_pid != 0 &&
        (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR)) {
        *out_timing_present_id = static_cast<u64>(gdt_pid);
    }
#endif
    if (result == vk::Result::eErrorOutOfDateKHR ||
        (result == vk::Result::eSuboptimalKHR && SurfaceSizeChanged())) {
        needs_recreation = true;
    } else if (result != vk::Result::eSuboptimalKHR) {
        Check<"present">(result);
    }
    frame_index = (frame_index + 1) % u32(acquired.size());
    return !needs_recreation;
}

u32 Swapchain::DrainPresentTimings(std::span<PresentTimingSample> out) {
#ifdef VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME
    if (google_display_timing_active && swapchain && !out.empty() &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPastPresentationTimingGOOGLE) {
        constexpr u32 kMaxBatch = 32;
        u32 batch_cap = std::min<u32>(u32(out.size()), kMaxBatch);
        std::array<VkPastPresentationTimingGOOGLE, kMaxBatch> reports{};
        const VkResult res = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPastPresentationTimingGOOGLE(
            static_cast<VkDevice>(instance.GetDevice()), static_cast<VkSwapchainKHR>(swapchain),
            &batch_cap, reports.data());
        if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
            return 0;
        }
        const u32 count = std::min<u32>(batch_cap, u32(out.size()));
        for (u32 i = 0; i < count; ++i) {
            PresentTimingSample s{};
            s.present_id = reports[i].presentID;
            s.first_pixel_vis_ns = reports[i].actualPresentTime;
            s.first_pixel_out_ns = reports[i].actualPresentTime;
            s.same_clock_as_host = true;
            out[i] = s;
        }
        return count;
    }
#endif
#if defined(VK_EXT_PRESENT_TIMING_EXTENSION_NAME) && defined(VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && \
    defined(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) &&                                      \
    defined(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&                                   \
    defined(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME)
    if (!present_timing_active || pt_stall_guard.Tripped() || !swapchain || out.empty() ||
        !VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPastPresentationTimingEXT) {
        return 0;
    }
    static const bool stall_guard_enabled = [] {
        const char* env = std::getenv("BB_PRESENT_TIMING_GUARD");
        return !(env && env[0] == '0');
    }();
    constexpr u32 kMaxBatch = 32;
    constexpr u32 kMaxStages = 4;
    const u32 batch_cap = std::min<u32>(u32(out.size()), kMaxBatch);
    std::array<VkPresentStageTimeEXT, kMaxBatch * kMaxStages> stage_buf{};
    std::array<VkPastPresentationTimingEXT, kMaxBatch> reports{};
    for (u32 i = 0; i < batch_cap; ++i) {
        reports[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
        reports[i].presentStageCount = kMaxStages;
        reports[i].pPresentStages = &stage_buf[i * kMaxStages];
    }
    VkPastPresentationTimingInfoEXT query_info{};
    query_info.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT;
    // Allow partial results so the driver never blocks waiting for later pipeline stages to finish
    // before returning already-available records (keep in-order delivery for cliff detection).
    query_info.flags = VK_PAST_PRESENTATION_TIMING_ALLOW_PARTIAL_RESULTS_BIT_EXT;
    query_info.swapchain = static_cast<VkSwapchainKHR>(swapchain);

    VkPastPresentationTimingPropertiesEXT props{};
    props.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT;
    props.presentationTimingCount = batch_cap;
    props.pPresentationTimings = reports.data();

    const u64 pt_t0 = BbFrameRate::NowMonotonicNs();
    const VkResult res = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPastPresentationTimingEXT(
        static_cast<VkDevice>(instance.GetDevice()), &query_info, &props);
    const u64 pt_t1 = BbFrameRate::NowMonotonicNs();
    const u64 pt_dur_ns = pt_t1 > pt_t0 ? (pt_t1 - pt_t0) : 0ull;
    if (stall_guard_enabled && pt_stall_guard.RecordCall(pt_dur_ns)) {
        present_timing_active = false;
        std::printf(
            "[PresentTiming] vkGetPastPresentationTimingEXT stalled (%.2f ms) — disabling "
            "hardware timing polling to protect frametime & latency (BB_PRESENT_TIMING_GUARD=0 to force)\n",
            double(pt_dur_ns) / 1e6);
        std::fflush(stdout);
    }
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        return 0;
    }
    auto to_ns = [](uint64_t raw, VkTimeDomainKHR domain) -> u64 {
        if (raw == 0) {
            return 0;
        }
#ifdef _WIN32
        if (domain == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) {
            static const double tick_to_ns = [] {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                return freq.QuadPart > 0 ? (1e9 / double(freq.QuadPart)) : 1.0;
            }();
            return static_cast<u64>(double(raw) * tick_to_ns);
        }
#else
        (void)domain;
#endif
        return raw;
    };
    const u32 count = std::min<u32>(props.presentationTimingCount, batch_cap);
    for (u32 i = 0; i < count; ++i) {
        const auto& r = reports[i];
        PresentTimingSample s{};
        s.present_id = r.presentId;
#ifdef _WIN32
        s.same_clock_as_host = (r.timeDomain == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR);
#else
        s.same_clock_as_host = (r.timeDomain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR);
#endif
        const u32 ns = std::min<u32>(r.presentStageCount, kMaxStages);
        for (u32 j = 0; j < ns; ++j) {
            const auto& st = r.pPresentStages[j];
            const u64 t_ns = to_ns(st.time, r.timeDomain);
            if (st.stage & VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT) {
                s.queue_end_ns = t_ns;
            }
            if (st.stage & VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT) {
                s.dequeued_ns = t_ns;
            }
            if (st.stage & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT) {
                s.first_pixel_out_ns = t_ns;
            }
            if (st.stage & VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT) {
                s.first_pixel_vis_ns = t_ns;
            }
        }
        out[i] = s;
    }
    return count;
#else
    (void)out;
    return 0;
#endif
}

} // namespace Vulkan

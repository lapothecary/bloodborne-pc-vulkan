// SPDX-License-Identifier: GPL-2.0-or-later
// bbport vulkan: the window's swapchain: its surface, format (SDR or HDR10 PQ), present mode,
// images with views, and the semaphores of acquire and present. Recreated on resizes; a
// minimised (0x0) window keeps the old one until it is back.
#pragma once

#include <atomic>
#include <mutex>
#include <span>
#include <vector>

#include "common/types.h"
#include "render/present_pacing.h"
#include "vulkan/vk_common.h"

namespace Frontend {
class WindowSDL;
}

namespace Vulkan {

class Instance;

struct PresentTimingSample {
    u64 present_id = 0;
    u64 queue_end_ns = 0;       ///< VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT
    u64 dequeued_ns = 0;        ///< VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT
    u64 first_pixel_out_ns = 0; ///< VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT
    u64 first_pixel_vis_ns = 0; ///< VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT
    bool same_clock_as_host = false;
};

struct AcquireTimings {
    u64 acquire_khr_ns = 0;
    u64 acquire_fence_ns = 0;
};

class Swapchain {
public:
    Swapchain(const Instance& instance, const Frontend::WindowSDL& window);
    ~Swapchain();
    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;

    /// A swapchain for the window's size (`width` x `height` when the surface leaves it open).
    void Recreate(u32 width, u32 height);
    /// Acquires the next image; false when the swapchain has to be recreated first.
    bool AcquireNextImage(AcquireTimings* out_timings = nullptr);
    /// Presents the acquired image; false when the swapchain has to be recreated.
    /// When `request_timing` is true and VK_EXT_present_timing or VK_GOOGLE_display_timing is
    /// active on this swapchain, attaches a unique monotonic present ID (written to
    /// `*out_timing_present_id`) and passive stage-feedback query to vkQueuePresentKHR.
    /// `desired_present_time_ns` (non-zero only with VK_GOOGLE_display_timing / gamescope) asks
    /// the compositor to latch the frame at that target scanout timestamp.
    bool Present(u64* out_timing_present_id = nullptr, bool request_timing = false,
                 u64 desired_present_time_ns = 0);
    /// Drains completed VK_EXT_present_timing or VK_GOOGLE_display_timing reports (non-blocking).
    u32 DrainPresentTimings(std::span<PresentTimingSample> out);
    bool HasPresentTiming() const noexcept {
        return (present_timing_active && !pt_stall_guard.Tripped()) || google_display_timing_active;
    }
    bool HasGoogleDisplayTiming() const noexcept {
        return google_display_timing_active;
    }
    u64 HardwareRefreshDurationNs() const noexcept {
        return pt_refresh_duration_ns;
    }
    u32 PresentTimingStageMask() const noexcept {
        return pt_stage_queries;
    }

    /// Switches the images to HDR10 (PQ) or back, when the surface supports it.
    void SetHDR(bool hdr);
    /// Updates live VK_EXT_hdr_metadata (Rec.2020 mastering luminance & MaxCLL/MaxFALL) when HDR10 is active.
    void UpdateHdrMetadata(float peak_nits, float paper_white);
    bool HasHDR() const {
        return supports_hdr;
    }
    bool GetHDR() const {
        return use_hdr;
    }

    bool IsPresentable() const {
        return swapchain && !zero_extent;
    }
    bool NeedsRecreation() const {
        return needs_recreation;
    }
    vk::Image Image() const {
        return images[image_index];
    }
    vk::ImageView ImageView() const {
        return views[image_index];
    }
    /// The SDR surface format (passes use this for SDR; HDR images take A2B10G10R10).
    vk::SurfaceFormatKHR GetSurfaceFormat() const {
        return sdr_format;
    }
    /// The active swapchain image format (A2B10G10R10UnormPack32 in HDR10, sdr_format otherwise).
    vk::Format GetActiveFormat() const {
        return use_hdr ? vk::Format::eA2B10G10R10UnormPack32 : sdr_format.format;
    }
    vk::Extent2D GetExtent() const {
        return extent;
    }
    u32 GetWidth() const {
        return width;
    }
    u32 GetHeight() const {
        return height;
    }
    u32 GetImageCount() const {
        return image_count;
    }
    vk::PresentModeKHR GetPresentMode() const {
        return present_mode;
    }
    /// Thread-safe check whether the active swapchain uses a VSync-throttled FIFO present mode.
    bool IsFifoPresentMode() const noexcept {
        return fifo_present_mode.load(std::memory_order_relaxed);
    }
    vk::Semaphore GetImageAcquiredSemaphore() const {
        return acquired[frame_index];
    }
    vk::Semaphore GetPresentReadySemaphore() const {
        return present_ready[image_index];
    }
    /// Timeline tick of the last present_scheduler submit that waited on the next acquire slot.
    u64 PendingAcquireTick() const noexcept {
        return frame_index < acquired_submit_ticks.size() ? acquired_submit_ticks[frame_index] : 0;
    }
    /// Timeline tick of the last present_scheduler submit that wrote and signaled the current image.
    u64 PendingImageTick() const noexcept {
        return image_index < image_submit_ticks.size() ? image_submit_ticks[image_index] : 0;
    }
    /// Records the present_scheduler timeline tick that consumes acquired[frame_index] and signals
    /// present_ready[image_index] so neither binary semaphore is ever reused while still in flight.
    void NotePresentSubmitted(u64 present_tick) noexcept {
        if (frame_index < acquired_submit_ticks.size()) {
            acquired_submit_ticks[frame_index] = present_tick;
        }
        if (image_index < image_submit_ticks.size()) {
            image_submit_ticks[image_index] = present_tick;
        }
    }

    /// True when Swapchain::Present() submits to the shared draw graphics queue (caller must
    /// hold Scheduler::submit_mutex around Present()). False when using a dedicated present queue.
    bool PresentUsesGraphicsQueue() const noexcept {
        return active_present_uses_graphics_queue;
    }
    const char* PresentQueueTag() const noexcept {
        return active_present_queue_tag;
    }

private:
    void ChooseFormat();
    void ChoosePresentMode();
    /// Extent, image count, transform and alpha mode from the surface's capabilities.
    void QuerySurface();
    bool SurfaceSizeChanged() const;
    void Create(u32 width, u32 height, bool submit_mutex_held = false);
    /// The views and semaphores (and the swapchain unless it is being retired).
    void DestroyResources(bool submit_mutex_held = false);

    const Instance& instance;
    vk::SurfaceKHR surface;
    vk::SwapchainKHR swapchain{};
    vk::SurfaceFormatKHR sdr_format{};
    vk::PresentModeKHR present_mode = vk::PresentModeKHR::eFifo;
    std::atomic<bool> fifo_present_mode{true};
    vk::Extent2D extent{};
    vk::SurfaceTransformFlagBitsKHR transform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    vk::CompositeAlphaFlagBitsKHR composite_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    std::vector<vk::Image> images;
    std::vector<vk::ImageView> views;
    std::vector<vk::Semaphore> acquired;      ///< per acquire slot (>= 8)
    std::vector<u64> acquired_submit_ticks;   ///< present_scheduler tick consuming acquired[slot]
    std::vector<vk::Semaphore> present_ready; ///< per swapchain image
    std::vector<u64> image_submit_ticks;      ///< present_scheduler tick signaling present_ready[img]
    vk::Fence acquire_fence{};                ///< ensures WSI finished prior present before reuse
    vk::Queue active_present_queue{};
    u32 active_present_family = 0;
    bool active_present_uses_graphics_queue = true;
    const char* active_present_queue_tag = "shared-gfx";
    std::mutex* active_present_shared_mutex = nullptr;
    bool present_timing_active = false;
    bool google_display_timing_active = false;
    bool pt_same_clock_as_host = false;
    PresentPacing::PresentTimingStallGuard pt_stall_guard{};
    u32 pt_stage_queries = 0;
    u64 pt_time_domain_id = 0;
    u64 pt_refresh_duration_ns = 0;
    u64 pt_next_present_id = 0;
    u32 gdt_next_present_id = 0;
    int pt_time_domain = -1;
    u32 width = 0;
    u32 height = 0;
    u32 image_count = 0;
    u32 image_index = 0;
    u32 frame_index = 0;
    bool needs_recreation = true;
    bool zero_extent = false; ///< the surface was 0x0 (minimised) at the last Create
    bool use_hdr = false;
    bool supports_hdr = false;
};

} // namespace Vulkan

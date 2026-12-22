// SPDX-License-Identifier: GPL-2.0-or-later
// Built-in per-frame Frametime & Hardware Display Timing Trace Recorder.
//
// Captures a compact CapFrameX-compatible JSON trace into `logs/frametime_YYYYMMDD_HHMMSS.json`
// containing:
//   - Exact post-vkQueuePresentKHR intervals (`MsBetweenPresents`)
//   - Real hardware scanout & GPU queue-end timestamps via VK_EXT_present_timing when supported
//     (`MsBetweenDisplayChange`, `MsUntilDisplayed`, `MsUntilQueueEnd`)
//   - Complete per-frame internal engine stage breakdown (`WaitQMs`, `AcqMs`, `RecMs`, `WaitSubMs`,
//     `FlushMs`, `WaitGpuMs`, `PaceMs`, `PaceOverMs`, `MsInPresentAPI`, `GpuBusy`, `MainMs`,
//     `GnmMs`, `StageBMs`, `QueuedPresents`, `Draws`)
//   - CapFrameX-style consecutive delta smoothness buckets (<2/<4/<8/<12/>12 ms) & percentiles.
//
// Zero overhead when idle (single relaxed atomic check on bb:Present).
#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "common/types.h"
#include "vulkan/swapchain.h"

namespace BbFrameTrace {

enum class State : int {
    Idle = 0,
    ArmedWaitClose = 1, ///< Armed from Insert menu: starts 0.5 s after menu closes
    Gracing = 2,        ///< 0.5 s settle window after menu close (skips MenuMan close hitch)
    Recording = 3,      ///< Actively recording per-frame samples into preallocated buffer
    Draining = 4,       ///< Collecting final VK_EXT_present_timing reports before async JSON write
};

struct Meta {
    std::string gpu_name;
    std::string cpu_name;
    std::string driver_info;
    std::string present_mode;
    std::string present_queue_tag;
    std::string upscaler_label;
    std::string low_latency;
    std::string location;
    u32 width = 0;
    u32 height = 0;
    u32 swapchain_images = 0;
    int display_hz = 0;
    u64 hw_refresh_ns = 0;
    int fps_cap = 0;
    bool post_blit_pace = true;
    bool strict_present_order = false;
    bool present_timing_active = false;
    u32 present_timing_stages = 0;
    // Privacy-safe aggregate system vs process resource averages over the capture (-1 = n/a).
    float sys_cpu_pct = -1.0f;
    float proc_cpu_pct = -1.0f;
    float bg_cpu_pct = -1.0f;
    float gpu_drv_util_pct = -1.0f;
    float vram_proc_gb = 0.0f;
    float vram_sys_gb = 0.0f;
    float vram_total_gb = 0.0f;
    float bg_vram_gb = -1.0f;
    float ram_proc_gb = 0.0f;
    float ram_sys_gb = 0.0f;
    float ram_total_gb = 0.0f;
    float bg_ram_gb = -1.0f;
};

struct FrameRecord {
    u64 present_ts_ns = 0;       ///< Monotonic timestamp right after vkQueuePresentKHR
    u64 present_call_ns = 0;     ///< Monotonic timestamp right before vkQueuePresentKHR
    u64 timing_present_id = 0;   ///< VK_KHR_present_id2 ID when VK_EXT_present_timing active
    u32 frame_number = 0;
    u32 draws = 0;
    u32 queued_presents = 0;
    u32 csm_builds = 0;
    u32 csm_fallbacks = 0;
    u32 csm_invals = 0;
    u32 csm_inval_dg = 0;
    u32 csm_inval_splits = 0;
    u32 csm_static_nodes = 0;
    float pres_dt_ms = 0.0f;     ///< MsBetweenPresents
    float pres_api_ms = 0.0f;    ///< MsInPresentAPI (submit_mutex + vkQueuePresentKHR)
    float wait_q_ms = 0.0f;
    float acq_ms = 0.0f;
    float rec_ms = 0.0f;
    float w_sub_ms = 0.0f;
    float flush_ms = 0.0f;
    float w_gpu_ms = 0.0f;
    float pace_ms = 0.0f;
    float pace_over_ms = 0.0f;
    float main_ms = 0.0f;
    float gnm_ms = 0.0f;
    float sb_ms = 0.0f;
    float gpu_busy_ms = 0.0f;
};

struct UiStatus {
    State state = State::Idle;
    float elapsed_sec = 0.0f;
    float target_sec = 30.0f;
    u32 frames_recorded = 0;
    bool hw_present_timing = false;
    std::string last_saved_file;
    std::string last_summary;
};

/// Called from Insert menu (or hotkey): arms a `duration_sec` capture (starts 0.5 s after menu closes).
void ArmFromMenu(float duration_sec = 30.0f);

/// Stops an armed or active capture early (writes whatever was recorded if Recording).
void StopEarly();

/// True when FrameTrace is non-Idle or waiting for BB_TRACE_FRAMES auto-capture.
[[nodiscard]] bool Active() noexcept;

/// Records hardware present-timing support once at session start so UI stays accurate while idle.
void NotePresentTimingSupport(bool active) noexcept;

/// True while actively recording (Presenter should attach VK_EXT_present_timing feedback queries).
[[nodiscard]] bool ShouldRequestPresentTiming() noexcept;

/// True while recording or draining final VK_EXT_present_timing packets.
[[nodiscard]] bool ShouldDrainPresentTiming() noexcept;

/// Present thread: feeds a single presented frame (plus auto-trigger check for BB_TRACE_FRAMES).
void OnFramePresented(const FrameRecord& rec, const Meta& meta, bool menu_open);

/// Present thread: stitches drained VK_EXT_present_timing reports back to recorded frames by presentId.
void OnPresentTimingsDrained(std::span<const Vulkan::PresentTimingSample> samples);

/// UI thread: snapshot of live capture status for the Insert menu button & progress text.
UiStatus GetUiStatus();

/// Called on Presenter teardown: flushes any in-progress capture and joins the writer thread.
void Shutdown();

} // namespace BbFrameTrace

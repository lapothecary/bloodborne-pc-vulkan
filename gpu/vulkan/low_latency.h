// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan Low Latency manager: NVIDIA Reflex (VK_NV_low_latency2) and AMD Anti-Lag 2
// (VK_AMD_anti_lag). Thread-safe across MOMainThread (simulation/pacer), bb:GpuComm (render
// submit), and bb:Present (swapchain recreate & present) with zero static PT_TLS overhead.
#pragma once

#include <cstdint>

#include "common/types.h"
#include "render/present_pacing.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;

namespace LowLatency {

/// Initializes the low-latency backend from the active Vulkan device (called by Instance).
void Init(const Instance& instance);

/// Tears down low-latency resources before the Vulkan device is destroyed (called by Instance).
void Shutdown();

/// Registers the newly created swapchain and applies the active sleep mode (called by Swapchain).
void AttachSwapchain(vk::SwapchainKHR swapchain);

/// Unregisters the active swapchain before it is destroyed or recreated (called by Swapchain).
void DetachSwapchain();

/// Serializes externally synchronized VkSwapchainKHR operations (`vkAcquireNextImageKHR`,
/// `vkQueuePresentKHR`) against concurrent VK_NV_low_latency2 calls (`vkSetLatencyMarkerNV`,
/// `vkLatencySleepNV`, `vkGetLatencyTimingsNV`) from main / recording threads. No-op when
/// NVIDIA Reflex is not active.
class ScopedSwapchainAccess {
public:
    ScopedSwapchainAccess() noexcept;
    ~ScopedSwapchainAccess() noexcept;
    ScopedSwapchainAccess(const ScopedSwapchainAccess&) = delete;
    ScopedSwapchainAccess& operator=(const ScopedSwapchainAccess&) = delete;

private:
    bool locked = false;
};

/// Applies live mode changes from BbSettings::Get().low_latency (fast atomic check).
/// For AMD Anti-Lag 2, mid-frame calls are deferred to SyncModeAtFrameBoundary() on bb:Present so
/// toggling Anti-Lag 2 in menus never calls vkAntiLagUpdateAMD mid-present (avoids 190 ms stalls).
void SyncModeIfChanged();

/// Applies pending Low Latency mode changes cleanly at the swapchain frame boundary on bb:Present
/// (immediately after vkQueuePresentKHR finishes, with zero in-flight present calls).
void SyncModeAtFrameBoundary();

/// Marks the end of the previous simulation frame on MOMainThread (before pacer/latency sleep).
void EndSimulationFrame();

/// Performs driver-paced low-latency sleep before simulation/input sampling.
/// Returns true if a driver low-latency call was executed (caller should refresh monotonic clock).
bool Sleep(bool loading_burst);

/// Starts a new simulation frame and emits SIMULATION_START + INPUT_SAMPLE markers (and the single
/// per-frame AMD Anti-Lag 2 INPUT stage immediately after FPS-cap sleep, before input polling).
/// Returns the monotonically increasing present ID (>= 1) for this simulation frame.
u64 BeginSimulationFrame(bool loading_burst = false);

/// Assigns a strictly monotonically increasing present ID (>= 1) for a frame being prepared on
/// bb:GpuComm (Presenter::PrepareFrame).
u64 AssignRenderPresentId();

/// Looks up the monotonic simulation-start timestamp (BbFrameRate::NowMonotonicNs) recorded for
/// `present_id` by BeginSimulationFrame(), or 0 if not found / synthetic flip.
u64 LookupFrameStartNs(u64 present_id) noexcept;

/// Emits RENDERSUBMIT_START / RENDERSUBMIT_END markers on bb:GpuComm.
void MarkRenderSubmitStart(u64 present_id);
void MarkRenderSubmitEnd(u64 present_id);

/// Records the Vulkan timeline semaphore and completion tick of a submitted frame so Reflex
/// Sleep() can wake immediately once the GPU finishes the just-submitted frame (BB_REFLEX_GPU_WAKE).
void RecordFrameGpuWork(u64 present_id, vk::Semaphore timeline_sema, u64 timeline_value);

/// Emits PRESENT_START / PRESENT_END markers (and AMD Anti-Lag 2 present stage) on bb:Present.
void MarkPresentStart(u64 present_id);
void MarkPresentEnd(u64 present_id);

/// Polls NVIDIA Reflex frame timings at 1 Hz (non-blocking) to populate BbStats telemetry.
void PollTimingsIfDue();

/// True when VK_NV_low_latency2 is active and enabled (Off returns false).
bool IsNvReflexActive() noexcept;

/// True when either NVIDIA Reflex or AMD Anti-Lag 2 is supported on the active device.
bool IsSupported() noexcept;

/// True when AMD Anti-Lag 2 is configured On by the user but automatically paused because an FPS
/// cap is active (override with BB_AMD_ANTILAG_CAPPED=1).
bool IsAmdCappedAutoPaused() noexcept;

/// True when AMD Anti-Lag 2 is configured On by the user but automatically paused because Frame
/// Generation (e.g. FSR 3.1 FG) is emitting multiple interpolated presents per simulation frame.
bool IsAmdFrameGenAutoPaused() noexcept;

/// True when AMD Anti-Lag 2 is temporarily or session-paused by the >=50 ms stall watchdog.
bool IsAmdWatchdogPaused() noexcept;

/// Resolves the effective low-latency mode (enforces NVIDIA Reflex On when DLSS-G is active, and
/// auto-pauses AMD Anti-Lag 2 when an FPS cap is active unless BB_AMD_ANTILAG_CAPPED=1).
int EffectiveMode(int backend, int raw_mode) noexcept;

using Vulkan::PresentPacing::ShouldSkipNvSleepForIdleGpu;
using Vulkan::PresentPacing::ValidateNvLatencyReport;

/// Human-readable active status string for logs/HUD (e.g. "NVIDIA Reflex (On + Boost)").
const char* StatusLabel() noexcept;

} // namespace LowLatency

} // namespace Vulkan

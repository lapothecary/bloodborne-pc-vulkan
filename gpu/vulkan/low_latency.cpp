// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan/low_latency.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <shared_mutex>

#include "bbport_frame_rate.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "common/logging/log.h"
#include "platform/videoout/display.h"
#include "vulkan/instance.h"

namespace Vulkan::LowLatency {

namespace {

std::shared_timed_mutex g_swapchain_mutex;
vk::Device g_device{};
vk::SwapchainKHR g_swapchain{};
vk::Semaphore g_sleep_semaphore{};

std::atomic<int> g_backend{BbSettings::LowLatencyBackendNone};
std::atomic<int> g_applied_mode{-1};

std::atomic<u64> g_sleep_sema_value{0};
std::atomic<u64> g_pending_sleep_val{0};
std::atomic<u64> g_pending_poll_ns{0};
std::atomic<u64> g_cooldown_until_ns{0};
std::atomic<u32> g_consecutive_timeouts{0};
std::atomic<u32> g_sleep_timeouts{0};
std::atomic<u64> g_next_sim_id{0};
std::atomic<u64> g_active_sim_id{0};
std::atomic<u64> g_last_render_id{0};
std::atomic<u64> g_amd_last_present_id{0};
std::array<std::atomic<u64>, 64> g_amd_input_ids{};
std::atomic<u32> g_amd_stall_count{0};
std::atomic<u64> g_amd_cooldown_until_ns{0};
std::atomic<bool> g_amd_session_disabled{false};
std::atomic<u64> g_last_timings_poll_ns{0};

constexpr u64 kAmdStallWatchdogNs = 50'000'000ull; // 50 ms driver stall watchdog threshold

u64 NowNs() noexcept {
    return BbFrameRate::NowMonotonicNs();
}

bool AmdAllowWhenCapped() noexcept {
    static const bool allow = [] {
        const char* env = std::getenv("BB_AMD_ANTILAG_CAPPED");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    return allow;
}

bool AmdWatchdogPausedNow(u64 now_ns) noexcept {
    if (g_amd_session_disabled.load(std::memory_order_acquire)) {
        return true;
    }
    const u64 until_ns = g_amd_cooldown_until_ns.load(std::memory_order_acquire);
    return until_ns != 0 && now_ns < until_ns;
}

void ResetAmdTracking() noexcept {
    g_amd_last_present_id.store(0, std::memory_order_relaxed);
    for (auto& slot : g_amd_input_ids) {
        slot.store(0, std::memory_order_relaxed);
    }
}

void TripAmdWatchdog(u64 stall_ns, const char* stage, u64 frame_id) noexcept {
    const u32 cnt = g_amd_stall_count.fetch_add(1, std::memory_order_relaxed) + 1u;
    const u64 now_ns = NowNs();
    const char* action = "5s cooldown";
    if (cnt >= 3u) {
        g_amd_session_disabled.store(true, std::memory_order_release);
        action = "disabled for session";
    } else if (cnt == 2u) {
        g_amd_cooldown_until_ns.store(now_ns + 30'000'000'000ull, std::memory_order_release);
        action = "30s cooldown";
    } else {
        g_amd_cooldown_until_ns.store(now_ns + 5'000'000'000ull, std::memory_order_release);
    }
    std::printf(
        "[LowLatency] AMD Anti-Lag 2 stalled for %.1f ms (stage=%s, id=%llu, count=%u) — %s\n",
        double(stall_ns) / 1e6, stage ? stage : "?", static_cast<unsigned long long>(frame_id),
        cnt, action);
    std::fflush(stdout);
}

// Smoothed frame-start interval (ms) for bounding Reflex sleep after transient hitches
// (BB_REFLEX_CAP) and ring of submitted GPU timeline completions (BB_REFLEX_GPU_WAKE).
struct FrameGpuWork {
    u64 id = 0;
    vk::Semaphore semaphore{};
    u64 value = 0;
};
struct FrameSimStart {
    u64 id = 0;
    u64 start_ns = 0;
};
std::mutex g_gpu_work_mutex;
std::array<FrameGpuWork, 64> g_gpu_work{};
FrameGpuWork g_latest_gpu_work{};
std::mutex g_sim_start_mutex;
std::array<FrameSimStart, 64> g_sim_starts{};
std::atomic<u64> g_last_frame_start_ns{0};
std::atomic<u64> g_smoothed_frame_us{0};

void ApplyModeLocked(int mode) {
    const int backend = g_backend.load(std::memory_order_acquire);
    if (!g_device || backend == BbSettings::LowLatencyBackendNone) {
        g_applied_mode.store(BbSettings::LowLatencyOff, std::memory_order_release);
        return;
    }

#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendNvReflex) {
        if (!g_swapchain) {
            return;
        }
        const bool enable = (mode != BbSettings::LowLatencyOff);
        const bool boost = (mode == BbSettings::LowLatencyBoost);
        // minimumIntervalUs = 0: BbFrameRate + Presenter enforce the exact FPS cap with
        // sub-0.15 ms jitter; Reflex sleeps strictly when the GPU/VSync queue backs up.
        const vk::LatencySleepModeInfoNV sleep_mode{
            .lowLatencyMode = enable ? vk::True : vk::False,
            .lowLatencyBoost = (enable && boost) ? vk::True : vk::False,
            .minimumIntervalUs = 0u,
        };
        const vk::Result res = g_device.setLatencySleepModeNV(g_swapchain, sleep_mode);
        if (res == vk::Result::eSuccess) {
            const int prev = g_applied_mode.exchange(mode, std::memory_order_acq_rel);
            if (prev != mode) {
                std::printf("Low Latency: NVIDIA Reflex -> %s\n",
                            mode == BbSettings::LowLatencyBoost
                                ? "On + Boost"
                                : (mode == BbSettings::LowLatencyOn ? "On" : "Off"));
                std::fflush(stdout);
            }
        } else {
            std::printf("Low Latency: vkSetLatencySleepModeNV failed: %s\n",
                        vk::to_string(res).c_str());
            std::fflush(stdout);
            LOG_WARNING(Render_Vulkan, "vkSetLatencySleepModeNV failed: {}", vk::to_string(res));
        }
        return;
    }
#endif

#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendAmdAntiLag) {
        const bool enable = (mode != BbSettings::LowLatencyOff);
        const int prev = g_applied_mode.exchange(mode, std::memory_order_acq_rel);
        if (!enable && prev != BbSettings::LowLatencyOff) {
            const vk::AntiLagDataAMD data{
                .mode = vk::AntiLagModeAMD::eOff,
                .maxFPS = 0u,
                .pPresentationInfo = nullptr,
            };
            g_device.antiLagUpdateAMD(data);
        }
        if (prev != mode) {
            ResetAmdTracking();
            if (!enable && IsAmdWatchdogPaused()) {
                std::printf("Low Latency: AMD Anti-Lag 2 -> Off (watchdog pause)\n");
            } else if (!enable && IsAmdFrameGenAutoPaused()) {
                std::printf("Low Latency: AMD Anti-Lag 2 -> Off (auto-paused while Frame Generation active)\n");
            } else if (!enable && IsAmdCappedAutoPaused()) {
                std::printf("Low Latency: AMD Anti-Lag 2 -> Off (auto-paused while FPS capped)\n");
            } else {
                std::printf("Low Latency: AMD Anti-Lag 2 -> %s\n", enable ? "On" : "Off");
            }
            std::fflush(stdout);
        }
        return;
    }
#endif
}

#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
void EmitNvMarker(u64 present_id, vk::LatencyMarkerNV marker) {
    if (present_id == 0 ||
        g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendNvReflex) {
        return;
    }
    const int mode = EffectiveMode(BbSettings::LowLatencyBackendNvReflex,
                                   BbSettings::Get().low_latency.load(std::memory_order_relaxed));
    if (mode == BbSettings::LowLatencyOff) {
        return;
    }
    // Non-blocking try_to_lock: never stall MOMainThread (2x back-to-back = 4 ms) or
    // bb:VkRecorder (2x = 4 ms) behind vkAcquireNextImageKHR / vkQueuePresentKHR on bb:Present.
    // Dropping an occasional telemetry marker during present is vastly better than a 2-4 ms hitch.
    std::shared_lock lock{g_swapchain_mutex, std::try_to_lock};
    if (!lock.owns_lock() || !g_device || !g_swapchain) {
        return;
    }
    const vk::SetLatencyMarkerInfoNV info{
        .presentID = present_id,
        .marker = marker,
    };
    g_device.setLatencyMarkerNV(g_swapchain, info);
}
#endif

} // namespace

int EffectiveMode(int backend, int raw_mode) noexcept {
    const int clamped = std::clamp(raw_mode, int(BbSettings::LowLatencyOff),
                                   int(BbSettings::LowLatencyBoost));
    if (backend == BbSettings::LowLatencyBackendNone) {
        return BbSettings::LowLatencyOff;
    }
    if (backend == BbSettings::LowLatencyBackendNvReflex &&
        clamped == BbSettings::LowLatencyOff &&
        BbSettings::IsDlssFrameGen(BbSettings::EffectiveFrameGen())) {
        return BbSettings::LowLatencyOn;
    }
    if (backend == BbSettings::LowLatencyBackendAmdAntiLag) {
        if (clamped == BbSettings::LowLatencyOff) {
            return BbSettings::LowLatencyOff;
        }
        if (AmdWatchdogPausedNow(NowNs())) {
            return BbSettings::LowLatencyOff;
        }
        // Under Frame Generation (e.g. FSR 3.1 FG), multiple interpolated presents are emitted per
        // simulation frame, breaking VK_AMD_anti_lag's 1:1 INPUT->PRESENT contract and triggering
        // ~199 ms driver stalls on INPUT (observed on RX 9070 XT). Auto-pause while FG is active.
        if (BbSettings::Get().frame_generation.load(std::memory_order_relaxed) !=
            BbSettings::FrameGenOff) {
            return BbSettings::LowLatencyOff;
        }
        // Under an active FPS cap, BbFrameRate + PresentPacer + dedicated present queue already
        // hold the frame queue at 0..1; AMD Anti-Lag 2 sleeps ~0.0..0.4 ms while risking 200 ms
        // driver timeouts on dual-queue present. Auto-pause while capped unless explicitly forced.
        if (!AmdAllowWhenCapped() && BbFrameRate::EffectiveLimit() > 0) {
            return BbSettings::LowLatencyOff;
        }
        return BbSettings::LowLatencyOn;
    }
    return clamped;
}

bool IsAmdFrameGenAutoPaused() noexcept {
    if (g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendAmdAntiLag) {
        return false;
    }
    if (BbSettings::Get().low_latency.load(std::memory_order_relaxed) == BbSettings::LowLatencyOff) {
        return false;
    }
    return BbSettings::Get().frame_generation.load(std::memory_order_relaxed) !=
           BbSettings::FrameGenOff;
}

bool IsAmdCappedAutoPaused() noexcept {
    if (g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendAmdAntiLag) {
        return false;
    }
    if (BbSettings::Get().low_latency.load(std::memory_order_relaxed) == BbSettings::LowLatencyOff) {
        return false;
    }
    return !AmdAllowWhenCapped() && BbFrameRate::EffectiveLimit() > 0;
}

bool IsAmdWatchdogPaused() noexcept {
    if (g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendAmdAntiLag) {
        return false;
    }
    return AmdWatchdogPausedNow(NowNs());
}

void Init(const Instance& instance) {
    std::unique_lock lock{g_swapchain_mutex};
    g_device = instance.GetDevice();
    g_swapchain = vk::SwapchainKHR{};
    g_sleep_semaphore = vk::Semaphore{};
    g_sleep_sema_value.store(0, std::memory_order_relaxed);
    g_pending_sleep_val.store(0, std::memory_order_relaxed);
    g_pending_poll_ns.store(0, std::memory_order_relaxed);
    g_cooldown_until_ns.store(0, std::memory_order_relaxed);
    g_consecutive_timeouts.store(0, std::memory_order_relaxed);
    g_sleep_timeouts.store(0, std::memory_order_relaxed);
    g_next_sim_id.store(0, std::memory_order_relaxed);
    g_active_sim_id.store(0, std::memory_order_relaxed);
    g_last_render_id.store(0, std::memory_order_relaxed);
    ResetAmdTracking();
    g_amd_stall_count.store(0, std::memory_order_relaxed);
    g_amd_cooldown_until_ns.store(0, std::memory_order_relaxed);
    g_amd_session_disabled.store(false, std::memory_order_relaxed);
    g_last_timings_poll_ns.store(0, std::memory_order_relaxed);
    g_last_frame_start_ns.store(0, std::memory_order_relaxed);
    g_smoothed_frame_us.store(0, std::memory_order_relaxed);
    {
        std::scoped_lock lk{g_gpu_work_mutex};
        g_gpu_work.fill(FrameGpuWork{});
        g_latest_gpu_work = FrameGpuWork{};
    }
    {
        std::scoped_lock lk{g_sim_start_mutex};
        g_sim_starts.fill(FrameSimStart{});
    }
    g_applied_mode.store(-1, std::memory_order_relaxed);
    BbStats::reflex_pc_latency_us.store(0, std::memory_order_relaxed);
    BbStats::low_latency_sleep_ns.store(0, std::memory_order_relaxed);

    int backend = BbSettings::LowLatencyBackendNone;
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (instance.IsLowLatency2Supported()) {
        vk::SemaphoreTypeCreateInfo type_info{
            .semaphoreType = vk::SemaphoreType::eTimeline,
            .initialValue = 0,
        };
        vk::SemaphoreCreateInfo sema_info{
            .pNext = &type_info,
        };
        auto [res, sema] = g_device.createSemaphore(sema_info);
        if (res == vk::Result::eSuccess) {
            g_sleep_semaphore = sema;
            backend = BbSettings::LowLatencyBackendNvReflex;
        } else {
            LOG_WARNING(Render_Vulkan, "Low Latency: failed to create timeline semaphore ({})",
                        vk::to_string(res));
        }
    }
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendNone && instance.IsAmdAntiLagSupported()) {
        backend = BbSettings::LowLatencyBackendAmdAntiLag;
    }
#endif

    g_backend.store(backend, std::memory_order_release);
    BbSettings::ConfigureLowLatencySupport(backend);

    if (backend == BbSettings::LowLatencyBackendNvReflex) {
        std::printf("Low Latency: NVIDIA Reflex (VK_NV_low_latency2) ready\n");
    } else if (backend == BbSettings::LowLatencyBackendAmdAntiLag) {
        std::printf("Low Latency: AMD Anti-Lag 2 (VK_AMD_anti_lag) ready\n");
    } else {
        std::printf("Low Latency: unavailable on this GPU/driver\n");
    }
}

void Shutdown() {
    std::unique_lock lock{g_swapchain_mutex};
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    if (g_device &&
        g_backend.load(std::memory_order_relaxed) == BbSettings::LowLatencyBackendAmdAntiLag &&
        g_applied_mode.load(std::memory_order_relaxed) != BbSettings::LowLatencyOff) {
        const vk::AntiLagDataAMD data{
            .mode = vk::AntiLagModeAMD::eOff,
            .maxFPS = 0u,
            .pPresentationInfo = nullptr,
        };
        g_device.antiLagUpdateAMD(data);
    }
#endif
    if (g_device && g_sleep_semaphore) {
        g_device.destroySemaphore(g_sleep_semaphore);
        g_sleep_semaphore = vk::Semaphore{};
    }
    g_swapchain = vk::SwapchainKHR{};
    g_device = vk::Device{};
    g_backend.store(BbSettings::LowLatencyBackendNone, std::memory_order_release);
    g_applied_mode.store(-1, std::memory_order_release);
    g_pending_sleep_val.store(0, std::memory_order_relaxed);
    g_pending_poll_ns.store(0, std::memory_order_relaxed);
    g_cooldown_until_ns.store(0, std::memory_order_relaxed);
    g_consecutive_timeouts.store(0, std::memory_order_relaxed);
    g_sleep_timeouts.store(0, std::memory_order_relaxed);
    g_last_frame_start_ns.store(0, std::memory_order_relaxed);
    g_smoothed_frame_us.store(0, std::memory_order_relaxed);
    {
        std::scoped_lock lk{g_gpu_work_mutex};
        g_gpu_work.fill(FrameGpuWork{});
        g_latest_gpu_work = FrameGpuWork{};
    }
    {
        std::scoped_lock lk{g_sim_start_mutex};
        g_sim_starts.fill(FrameSimStart{});
    }
    BbStats::reflex_pc_latency_us.store(0, std::memory_order_relaxed);
}

void AttachSwapchain(vk::SwapchainKHR swapchain) {
    std::unique_lock lock{g_swapchain_mutex};
    g_swapchain = swapchain;
    g_applied_mode.store(-1, std::memory_order_relaxed);
    g_pending_sleep_val.store(0, std::memory_order_release);
    g_pending_poll_ns.store(0, std::memory_order_relaxed);
    g_cooldown_until_ns.store(0, std::memory_order_relaxed);
    g_consecutive_timeouts.store(0, std::memory_order_relaxed);
    const int backend = g_backend.load(std::memory_order_acquire);
    if (backend != BbSettings::LowLatencyBackendNone && g_swapchain) {
        const int want = EffectiveMode(
            backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed));
        ApplyModeLocked(want);
    }
}

void DetachSwapchain() {
    std::unique_lock lock{g_swapchain_mutex};
    g_swapchain = vk::SwapchainKHR{};
    g_pending_sleep_val.store(0, std::memory_order_release);
    g_pending_poll_ns.store(0, std::memory_order_relaxed);
    g_cooldown_until_ns.store(0, std::memory_order_relaxed);
    g_consecutive_timeouts.store(0, std::memory_order_relaxed);
    {
        std::scoped_lock lk{g_gpu_work_mutex};
        g_gpu_work.fill(FrameGpuWork{});
        g_latest_gpu_work = FrameGpuWork{};
    }
    {
        std::scoped_lock lk{g_sim_start_mutex};
        g_sim_starts.fill(FrameSimStart{});
    }
}

ScopedSwapchainAccess::ScopedSwapchainAccess() noexcept {
    if (g_backend.load(std::memory_order_relaxed) == BbSettings::LowLatencyBackendNvReflex &&
        EffectiveMode(BbSettings::LowLatencyBackendNvReflex,
                      BbSettings::Get().low_latency.load(std::memory_order_relaxed)) !=
            BbSettings::LowLatencyOff) {
        g_swapchain_mutex.lock();
        locked = true;
    }
}

ScopedSwapchainAccess::~ScopedSwapchainAccess() noexcept {
    if (locked) {
        g_swapchain_mutex.unlock();
    }
}

void SyncModeIfChanged() {
    const int backend = g_backend.load(std::memory_order_acquire);
    if (backend == BbSettings::LowLatencyBackendNone) {
        return;
    }
    // AMD Anti-Lag 2 mode switches MUST happen strictly at the swapchain frame boundary on
    // bb:Present (SyncModeAtFrameBoundary) after vkQueuePresentKHR returns; calling
    // vkAntiLagUpdateAMD(eOff) mid-frame from overlay/menu threads stalls the next Present ~190 ms.
    if (backend == BbSettings::LowLatencyBackendAmdAntiLag) {
        return;
    }
    const int want =
        EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed));
    if (want == g_applied_mode.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lock{g_swapchain_mutex};
    ApplyModeLocked(want);
    if (want == BbSettings::LowLatencyOff) {
        BbStats::reflex_pc_latency_us.store(0, std::memory_order_relaxed);
    }
}

void SyncModeAtFrameBoundary() {
    const int backend = g_backend.load(std::memory_order_acquire);
    if (backend == BbSettings::LowLatencyBackendNone) {
        return;
    }
    const int want =
        EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed));
    if (want == g_applied_mode.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock lock{g_swapchain_mutex};
    ApplyModeLocked(want);
    if (want == BbSettings::LowLatencyOff) {
        BbStats::reflex_pc_latency_us.store(0, std::memory_order_relaxed);
    }
}

void EndSimulationFrame() {
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    const u64 sim_id = g_active_sim_id.load(std::memory_order_relaxed);
    if (sim_id != 0) {
        EmitNvMarker(sim_id, vk::LatencyMarkerNV::eSimulationEnd);
    }
#endif
}

bool Sleep(bool loading_burst) {
    SyncModeIfChanged();
    const int backend = g_backend.load(std::memory_order_acquire);
    if (loading_burst || backend == BbSettings::LowLatencyBackendNone) {
        return false;
    }
    const int raw_mode = BbSettings::Get().low_latency.load(std::memory_order_relaxed);
    const int mode = EffectiveMode(backend, raw_mode);
    if (mode == BbSettings::LowLatencyOff) {
        return false;
    }

#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendNvReflex) {
        // When Reflex was only auto-enabled for DLSS Frame Generation (user left Low Latency
        // Off) and DLSS-G is currently paused (menus / title screen), skip vkLatencySleepNV so
        // DXGI layered swapchain + Reflex never stalls menu presents while no FG frames run.
        if (raw_mode == BbSettings::LowLatencyOff &&
            !BbStats::fg_active.load(std::memory_order_relaxed)) {
            return false;
        }

        // Per VK_NV_low_latency2 spec, never call vkLatencySleepNV again until the previous
        // signalSemaphore value has actually been reached. When a previous sleep woke early on
        // GPU completion (BB_REFLEX_GPU_WAKE), g_pending_poll_ns is 0 so we check immediately with
        // no cooldown penalty; on genuine driver timeouts we apply exponential backoff (0.5/2/5 s).
        const u64 now_ns = NowNs();
        if (const u64 pending_val = g_pending_sleep_val.load(std::memory_order_acquire);
            pending_val != 0) [[unlikely]] {
            const u64 poll_at = g_pending_poll_ns.load(std::memory_order_relaxed);
            if (poll_at != 0 && now_ns < poll_at) {
                return false;
            }
            if (poll_at != 0) {
                g_pending_poll_ns.store(now_ns + 250'000'000ull, std::memory_order_relaxed);
            }
            std::shared_lock lock{g_swapchain_mutex};
            if (!g_device || !g_sleep_semaphore) {
                return false;
            }
            const auto [cnt_res, cur_val] = g_device.getSemaphoreCounterValue(g_sleep_semaphore);
            if (cnt_res != vk::Result::eSuccess || cur_val < pending_val) {
                return false;
            }
            g_pending_sleep_val.store(0, std::memory_order_release);
            g_pending_poll_ns.store(0, std::memory_order_relaxed);
        }
        if (now_ns < g_cooldown_until_ns.load(std::memory_order_relaxed)) [[unlikely]] {
            return false;
        }

        // Bound Reflex sleep by cap_factor * smoothed frame time (4..20 ms; BB_REFLEX_CAP=0 uses
        // fixed 20 ms) and wake immediately once the GPU finishes the latest submitted frame
        // (BB_REFLEX_GPU_WAKE=0 disables early GPU wake). Prevents 10-20 ms post-hitch oversleeps
        // and CPU-bound / parity GPU idle bubbles when Q == 0.
        static const double cap_factor = [] {
            const char* env = std::getenv("BB_REFLEX_CAP");
            return env ? std::strtod(env, nullptr) : 2.0;
        }();
        static const bool gpu_wake = [] {
            const char* env = std::getenv("BB_REFLEX_GPU_WAKE");
            return !(env && env[0] == '0');
        }();

        const u64 submitted_id = g_active_sim_id.load(std::memory_order_acquire);
        auto snapshot_gpu_work = [&](u64 sim_id) -> FrameGpuWork {
            std::scoped_lock lk{g_gpu_work_mutex};
            if (sim_id != 0) {
                const auto& entry = g_gpu_work[sim_id % g_gpu_work.size()];
                if (entry.id == sim_id && entry.semaphore) {
                    return entry;
                }
            }
            return g_latest_gpu_work;
        };

        // If the GPU has already finished the latest submitted render frame and no completed
        // frames are queued for present (Q == 0, non-FG), there is zero GPU backlog to drain:
        // skip vkLatencySleepNV so Reflex cannot serialize CPU behind an already-idle GPU.
        if (gpu_wake && !BbStats::fg_active.load(std::memory_order_relaxed)) {
            const u32 queued_presents = BbVideoOut::QueuedPresentCount();
            if (queued_presents == 0u) {
                const FrameGpuWork latest = snapshot_gpu_work(submitted_id);
                if (latest.semaphore && latest.value != 0ull) {
                    std::shared_lock lock{g_swapchain_mutex};
                    if (g_device) {
                        const auto [gpu_res, gpu_val] =
                            g_device.getSemaphoreCounterValue(latest.semaphore);
                        if (gpu_res == vk::Result::eSuccess &&
                            ShouldSkipNvSleepForIdleGpu(gpu_wake, false, queued_presents, true,
                                                        gpu_val, latest.value)) {
                            return false;
                        }
                    }
                }
            }
        }

        vk::Device dev{};
        vk::Semaphore sema{};
        u64 wait_val = 0;
        {
            std::shared_lock lock{g_swapchain_mutex, std::chrono::milliseconds(2)};
            if (!lock.owns_lock() || !g_device || !g_swapchain || !g_sleep_semaphore) {
                return false;
            }
            wait_val = g_sleep_sema_value.fetch_add(1, std::memory_order_acq_rel) + 1;
            const vk::LatencySleepInfoNV sleep_info{
                .signalSemaphore = g_sleep_semaphore,
                .value = wait_val,
            };
            const vk::Result res = g_device.latencySleepNV(g_swapchain, sleep_info);
            if (res != vk::Result::eSuccess) {
                return false;
            }
            dev = g_device;
            sema = g_sleep_semaphore;
        }
        u64 timeout_ns = 20'000'000ull;
        const u64 smooth_us = g_smoothed_frame_us.load(std::memory_order_relaxed);
        if (cap_factor > 0.0 && smooth_us > 0) {
            const double capped_ms = std::clamp(cap_factor * (double(smooth_us) * 1e-3), 4.0, 20.0);
            timeout_ns = static_cast<u64>(capped_ms * 1e6);
        }
        const u64 t0 = NowNs();
        const u64 deadline_ns = t0 + timeout_ns;
        const vk::SemaphoreWaitInfo wait_info{
            .semaphoreCount = 1,
            .pSemaphores = &sema,
            .pValues = &wait_val,
        };
        vk::Result wait_res = vk::Result::eTimeout;
        bool woke_by_gpu = false;
        // Wait ONLY on our private Reflex semaphore (`sema`), never calling `vkWaitSemaphores` on
        // `draw_scheduler`'s shared timeline semaphore: on NVIDIA Linux + Wayland explicit sync,
        // concurrent `vkWaitSemaphores` waiters on the same `(SemSurf, wait_value)` collide in
        // `nv_drm_semsurf_fence_wait_ioctl` (`_semsurfAddWaiter`) and can strand `bb:DrawRec`.
        // Instead, poll GPU completion read-only via `getSemaphoreCounterValue` between 500 us
        // slices whenever Reflex sleeps past 500 us.
        while (true) {
            const u64 cur_ns = NowNs();
            if (cur_ns >= deadline_ns) {
                wait_res = vk::Result::eTimeout;
                break;
            }
            const u64 left_ns = deadline_ns - cur_ns;
            const u64 slice_ns = gpu_wake ? std::min<u64>(left_ns, 500'000ull) : left_ns;
            wait_res = dev.waitSemaphores(wait_info, slice_ns);
            if (wait_res != vk::Result::eTimeout) {
                break;
            }
            if (!gpu_wake || slice_ns >= left_ns) {
                break;
            }
            const FrameGpuWork work = snapshot_gpu_work(submitted_id);
            if (work.semaphore) {
                const auto [gpu_res, gpu_val] = dev.getSemaphoreCounterValue(work.semaphore);
                if (gpu_res == vk::Result::eSuccess && gpu_val >= work.value) {
                    const auto [cnt_res, cur_val] = dev.getSemaphoreCounterValue(sema);
                    if (cnt_res == vk::Result::eSuccess && cur_val >= wait_val) {
                        wait_res = vk::Result::eSuccess;
                    } else {
                        woke_by_gpu = true;
                    }
                    break;
                }
            }
        }
        const u64 t1 = NowNs();
        if (t1 > t0) {
            BbStats::low_latency_sleep_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        }
        if (woke_by_gpu) {
            // GPU already finished the submitted frame: wake immediately without penalty, while
            // tracking wait_val so we do not issue another vkLatencySleepNV until Reflex signals it.
            g_pending_sleep_val.store(wait_val, std::memory_order_release);
            g_pending_poll_ns.store(0, std::memory_order_relaxed);
            g_consecutive_timeouts.store(0, std::memory_order_relaxed);
            g_cooldown_until_ns.store(0, std::memory_order_relaxed);
        } else if (wait_res == vk::Result::eTimeout) [[unlikely]] {
            const u32 streak = g_consecutive_timeouts.fetch_add(1, std::memory_order_relaxed) + 1u;
            const u64 backoff_ns =
                (streak <= 1u) ? 500'000'000ull : ((streak == 2u) ? 2'000'000'000ull : 5'000'000'000ull);
            g_pending_sleep_val.store(wait_val, std::memory_order_release);
            g_pending_poll_ns.store(t1 + 250'000'000ull, std::memory_order_relaxed);
            g_cooldown_until_ns.store(t1 + backoff_ns, std::memory_order_relaxed);
            const u32 cnt = g_sleep_timeouts.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (cnt <= 3u || (cnt & 31u) == 0u) {
                std::printf(
                    "[LowLatency] vkLatencySleepNV wait timed out after %.1f ms (val=%llu, count=%u, "
                    "backoff=%.1fs) — pausing Reflex sleep until swapchain recovers\n",
                    double(timeout_ns) / 1e6, static_cast<unsigned long long>(wait_val), cnt,
                    double(backoff_ns) / 1e9);
                std::fflush(stdout);
            }
        } else if (wait_res == vk::Result::eSuccess) {
            g_consecutive_timeouts.store(0, std::memory_order_relaxed);
            g_cooldown_until_ns.store(0, std::memory_order_relaxed);
        }
        return true;
    }
#endif

#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendAmdAntiLag) {
        // AMD Anti-Lag 2 emits its single per-frame VK_ANTI_LAG_STAGE_INPUT_AMD call inside
        // BeginSimulationFrame() immediately AFTER our FPS-cap sleep (right before input polling,
        // matching VK_AMD_anti_lag spec), avoiding fake cap-sleep latency and duplicate INPUT calls.
        return false;
    }
#endif

    return false;
}

u64 BeginSimulationFrame(bool loading_burst) {
    const u64 now_ns = NowNs();
    const u64 prev_ns = g_last_frame_start_ns.exchange(now_ns, std::memory_order_relaxed);
    if (prev_ns != 0 && now_ns > prev_ns) {
        const u64 dt_us = (now_ns - prev_ns) / 1000ull;
        if (dt_us >= 500ull && dt_us <= 100'000ull) {
            const u64 prev_smooth = g_smoothed_frame_us.load(std::memory_order_relaxed);
            // Clip sudden hitch outliers so a single slow frame never inflates the Reflex cap.
            const u64 clipped =
                prev_smooth ? std::min<u64>(dt_us, prev_smooth * 2u) : std::min<u64>(dt_us, 33'333u);
            const u64 next_smooth =
                prev_smooth ? (prev_smooth * 7ull + clipped) / 8ull : clipped;
            g_smoothed_frame_us.store(next_smooth, std::memory_order_relaxed);
        }
    }
    // Keep simulation presentIDs strictly ahead of any loading/menu-only render flips so
    // AssignRenderPresentId() and RecordFrameGpuWork() stay 1:1 with g_active_sim_id.
    const u64 min_id = g_last_render_id.load(std::memory_order_acquire) + 1;
    u64 prev_sim = g_next_sim_id.load(std::memory_order_relaxed);
    u64 id = 0;
    while (true) {
        id = std::max(prev_sim + 1, min_id);
        if (g_next_sim_id.compare_exchange_weak(prev_sim, id, std::memory_order_acq_rel)) {
            break;
        }
    }
    g_active_sim_id.store(id, std::memory_order_release);
    const int backend = g_backend.load(std::memory_order_acquire);
    const bool ll_active =
        backend != BbSettings::LowLatencyBackendNone &&
        EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed)) !=
            BbSettings::LowLatencyOff;
    if (ll_active || BbStats::HudTelemetryActive()) {
        std::scoped_lock lk{g_sim_start_mutex};
        g_sim_starts[id % g_sim_starts.size()] = FrameSimStart{.id = id, .start_ns = now_ns};
    }

    if (backend == BbSettings::LowLatencyBackendNone) {
        return id;
    }

#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendNvReflex) {
        EmitNvMarker(id, vk::LatencyMarkerNV::eSimulationStart);
        EmitNvMarker(id, vk::LatencyMarkerNV::eInputSample);
        return id;
    }
#endif

#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendAmdAntiLag && !loading_burst) {
        if (g_applied_mode.load(std::memory_order_acquire) != BbSettings::LowLatencyOff &&
            EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed)) !=
                BbSettings::LowLatencyOff) {
            const u64 t0 = NowNs();
            bool called = false;
            {
                std::shared_lock lock{g_swapchain_mutex};
                if (g_device &&
                    g_applied_mode.load(std::memory_order_acquire) != BbSettings::LowLatencyOff) {
                    const vk::AntiLagPresentationInfoAMD pres_info{
                        .stage = vk::AntiLagStageAMD::eInput,
                        .frameIndex = id,
                    };
                    const vk::AntiLagDataAMD data{
                        .mode = vk::AntiLagModeAMD::eOn,
                        .maxFPS = 0u,
                        .pPresentationInfo = &pres_info,
                    };
                    g_device.antiLagUpdateAMD(data);
                    called = true;
                }
            }
            if (called) {
                g_amd_input_ids[id % g_amd_input_ids.size()].store(id, std::memory_order_release);
                const u64 t1 = NowNs();
                if (t1 > t0) {
                    const u64 dt_ns = t1 - t0;
                    BbStats::low_latency_sleep_ns.fetch_add(dt_ns, std::memory_order_relaxed);
                    if (dt_ns >= kAmdStallWatchdogNs) [[unlikely]] {
                        TripAmdWatchdog(dt_ns, "INPUT", id);
                    }
                }
            }
        }
    }
#endif

    return id;
}

u64 AssignRenderPresentId() {
    const u64 sim_id = g_active_sim_id.load(std::memory_order_acquire);
    u64 prev = g_last_render_id.load(std::memory_order_relaxed);
    while (true) {
        const u64 next = std::max(sim_id, prev + 1);
        if (g_last_render_id.compare_exchange_weak(prev, next, std::memory_order_acq_rel)) {
            return next;
        }
    }
}

u64 LookupFrameStartNs(u64 present_id) noexcept {
    if (present_id == 0) {
        return 0ull;
    }
    const int backend = g_backend.load(std::memory_order_relaxed);
    if ((backend == BbSettings::LowLatencyBackendNone ||
         EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed)) ==
             BbSettings::LowLatencyOff) &&
        !BbStats::HudTelemetryActive()) {
        return 0ull;
    }
    std::scoped_lock lk{g_sim_start_mutex};
    const auto& entry = g_sim_starts[present_id % g_sim_starts.size()];
    return (entry.id == present_id) ? entry.start_ns : 0ull;
}

void MarkRenderSubmitStart(u64 present_id) {
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    EmitNvMarker(present_id, vk::LatencyMarkerNV::eRendersubmitStart);
#else
    (void)present_id;
#endif
}

void MarkRenderSubmitEnd(u64 present_id) {
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    EmitNvMarker(present_id, vk::LatencyMarkerNV::eRendersubmitEnd);
#else
    (void)present_id;
#endif
}

void RecordFrameGpuWork(u64 present_id, vk::Semaphore timeline_sema, u64 timeline_value) {
    if (present_id == 0 || !timeline_sema) {
        return;
    }
    const int backend = g_backend.load(std::memory_order_relaxed);
    if (backend == BbSettings::LowLatencyBackendNone ||
        EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed)) ==
            BbSettings::LowLatencyOff) {
        return;
    }
    std::scoped_lock lk{g_gpu_work_mutex};
    const FrameGpuWork entry{
        .id = present_id,
        .semaphore = timeline_sema,
        .value = timeline_value,
    };
    g_gpu_work[present_id % g_gpu_work.size()] = entry;
    if (present_id >= g_latest_gpu_work.id) {
        g_latest_gpu_work = entry;
    }
}

void MarkPresentStart(u64 present_id) {
    if (present_id == 0) {
        return;
    }
    SyncModeIfChanged();
    const int backend = g_backend.load(std::memory_order_acquire);
    if (backend == BbSettings::LowLatencyBackendNone) {
        return;
    }
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendNvReflex) {
        EmitNvMarker(present_id, vk::LatencyMarkerNV::ePresentStart);
        return;
    }
#endif
#ifdef VK_AMD_ANTI_LAG_EXTENSION_NAME
    if (backend == BbSettings::LowLatencyBackendAmdAntiLag) {
        // Only emit PRESENT for frameIndex values that received a matching INPUT stage and are
        // strictly monotonic (never feed unpaired synthetic/loading flip IDs into AMD Anti-Lag 2).
        if (g_applied_mode.load(std::memory_order_acquire) != BbSettings::LowLatencyOff &&
            !AmdWatchdogPausedNow(NowNs()) &&
            present_id > g_amd_last_present_id.load(std::memory_order_relaxed) &&
            g_amd_input_ids[present_id % g_amd_input_ids.size()].load(std::memory_order_acquire) ==
                present_id) {
            const u64 t0 = NowNs();
            bool called = false;
            {
                std::shared_lock lock{g_swapchain_mutex};
                if (g_device &&
                    g_applied_mode.load(std::memory_order_acquire) != BbSettings::LowLatencyOff) {
                    const vk::AntiLagPresentationInfoAMD pres_info{
                        .stage = vk::AntiLagStageAMD::ePresent,
                        .frameIndex = present_id,
                    };
                    const vk::AntiLagDataAMD data{
                        .mode = vk::AntiLagModeAMD::eOn,
                        .maxFPS = 0u,
                        .pPresentationInfo = &pres_info,
                    };
                    g_device.antiLagUpdateAMD(data);
                    called = true;
                }
            }
            if (called) {
                g_amd_last_present_id.store(present_id, std::memory_order_relaxed);
                const u64 t1 = NowNs();
                if (t1 > t0 && (t1 - t0) >= kAmdStallWatchdogNs) [[unlikely]] {
                    TripAmdWatchdog(t1 - t0, "PRESENT", present_id);
                }
            }
        }
    }
#endif
}

void MarkPresentEnd(u64 present_id) {
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    EmitNvMarker(present_id, vk::LatencyMarkerNV::ePresentEnd);
#else
    (void)present_id;
#endif
}

void PollTimingsIfDue() {
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendNvReflex) {
        return;
    }
    const int mode = EffectiveMode(BbSettings::LowLatencyBackendNvReflex,
                                   BbSettings::Get().low_latency.load(std::memory_order_relaxed));
    if (mode == BbSettings::LowLatencyOff) {
        BbStats::reflex_pc_latency_us.store(0, std::memory_order_relaxed);
        return;
    }
    const u64 now_ns = NowNs();
    const u64 prev_ns = g_last_timings_poll_ns.load(std::memory_order_relaxed);
    if (prev_ns != 0 && now_ns < prev_ns + 1'000'000'000ull) {
        return;
    }
    g_last_timings_poll_ns.store(now_ns, std::memory_order_relaxed);

    if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkGetLatencyTimingsNV) {
        return;
    }

    std::shared_lock lock{g_swapchain_mutex, std::chrono::milliseconds(2)};
    if (!lock.owns_lock() || !g_device || !g_swapchain) {
        return;
    }
    std::array<vk::LatencyTimingsFrameReportNV, 64> reports{};
    vk::GetLatencyMarkerInfoNV info{
        .timingCount = u32(reports.size()),
        .pTimings = reports.data(),
    };
    g_device.getLatencyTimingsNV(g_swapchain, &info);
    if (info.timingCount == 0) {
        return;
    }
    // Take the median of the freshest valid completed frames (up to 16, sorted by presentID
    // descending) so stale ring entries or isolated NGX/DLSS outliers cannot poison HUD telemetry.
    const u32 n = std::min<u32>(info.timingCount, u32(reports.size()));
    std::array<u32, 64> order{};
    for (u32 i = 0; i < n; ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.begin() + n, [&](u32 a, u32 b) {
        return reports[a].presentID > reports[b].presentID;
    });
    const u64 newest_pid = g_last_render_id.load(std::memory_order_relaxed);
    std::array<u64, 16> valid_us{};
    u32 count = 0;
    for (u32 idx = 0; idx < n && count < valid_us.size(); ++idx) {
        const auto& r = reports[order[idx]];
        if (newest_pid > 128ull && r.presentID != 0ull && r.presentID + 128ull < newest_pid) {
            continue;
        }
        u64 pc_us = 0;
        if (ValidateNvLatencyReport(r.simStartTimeUs, r.inputSampleTimeUs,
                                    r.renderSubmitStartTimeUs, r.gpuRenderEndTimeUs,
                                    r.presentEndTimeUs, pc_us)) {
            valid_us[count++] = pc_us;
        }
    }
    if (count > 0) {
        std::sort(valid_us.begin(), valid_us.begin() + count);
        const u64 median_us = valid_us[count / 2u];
        BbStats::reflex_pc_latency_us.store(u32(median_us), std::memory_order_relaxed);
    }
#endif
}

bool IsNvReflexActive() noexcept {
    if (g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendNvReflex) {
        return false;
    }
    return EffectiveMode(BbSettings::LowLatencyBackendNvReflex,
                         BbSettings::Get().low_latency.load(std::memory_order_relaxed)) !=
           BbSettings::LowLatencyOff;
}

bool IsSupported() noexcept {
    return g_backend.load(std::memory_order_relaxed) != BbSettings::LowLatencyBackendNone;
}

const char* StatusLabel() noexcept {
    const int backend = g_backend.load(std::memory_order_relaxed);
    if (backend == BbSettings::LowLatencyBackendNone) {
        return "Unavailable";
    }
    const int mode =
        EffectiveMode(backend, BbSettings::Get().low_latency.load(std::memory_order_relaxed));
    if (backend == BbSettings::LowLatencyBackendNvReflex) {
        if (mode == BbSettings::LowLatencyBoost) return "NVIDIA Reflex (On + Boost)";
        if (mode == BbSettings::LowLatencyOn) return "NVIDIA Reflex (On)";
        return "NVIDIA Reflex (Off)";
    }
    if (mode != BbSettings::LowLatencyOff) {
        return "AMD Anti-Lag 2 (On)";
    }
    if (IsAmdWatchdogPaused()) {
        return "AMD Anti-Lag 2 (Paused: Watchdog)";
    }
    if (IsAmdFrameGenAutoPaused()) {
        return "AMD Anti-Lag 2 (Auto-Off: Frame Gen)";
    }
    if (IsAmdCappedAutoPaused()) {
        return "AMD Anti-Lag 2 (Auto-Off: FPS Cap)";
    }
    return "AMD Anti-Lag 2 (Off)";
}

} // namespace Vulkan::LowLatency

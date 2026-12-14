// SPDX-License-Identifier: GPL-2.0-or-later
// Lightweight Windows D3DKMTWaitForVerticalBlankEvent monitor VBlank watcher for non-VRR FIFO
// phase locking (60@120 Hz, 60@180 Hz, 60@240 Hz, etc.). Zero overhead on Linux (no-op stub) and
// automatically disables itself if FreeSync / G-Sync / VRR is detected.
#pragma once

#include <atomic>
#include <cstdint>

#include "render/present_pacing.h"

#ifdef _WIN32
#include <cstdio>
#include <thread>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "bbport_frame_rate.h"
#include "bbport_settings.h"
#endif

namespace Vulkan {

class Win32VblankWatch {
public:
    Win32VblankWatch() = default;
    ~Win32VblankWatch() {
        Stop();
    }
    Win32VblankWatch(const Win32VblankWatch&) = delete;
    Win32VblankWatch& operator=(const Win32VblankWatch&) = delete;

    void Start(void* hwnd) noexcept {
#ifdef _WIN32
        if (!hwnd || started.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        target_hwnd = hwnd;
        stop_requested.store(false, std::memory_order_release);
        worker = std::thread([this] { Run(); });
#else
        (void)hwnd;
#endif
    }

    void Stop() noexcept {
#ifdef _WIN32
        stop_requested.store(true, std::memory_order_release);
        if (worker.joinable()) {
            worker.join();
        }
        started.store(false, std::memory_order_release);
#endif
    }

    PresentPacing::VblankAnchor Snapshot(bool allow_lock) const noexcept {
        PresentPacing::VblankAnchor vb{};
#ifdef _WIN32
        if (!allow_lock || vrr_detected.load(std::memory_order_relaxed)) {
            return vb;
        }
        const std::uint64_t r = period_ns.load(std::memory_order_relaxed);
        const std::uint64_t t = last_vblank_ns.load(std::memory_order_relaxed);
        if (r > 0ull && t > 0ull) {
            vb.last_vblank_ns = t;
            vb.refresh_ns = r;
            vb.phase_frac = 0.25;
            vb.active = true;
        }
#else
        (void)allow_lock;
#endif
        return vb;
    }

private:
#ifdef _WIN32
    struct KmtOpenFromHdc {
        HDC hdc;
        UINT adapter;
        LUID luid;
        UINT source;
    };
    struct KmtWaitVblank {
        UINT adapter;
        UINT device;
        UINT source;
    };
    struct KmtClose {
        UINT adapter;
    };

    void Run() noexcept {
        // Never use THREAD_PRIORITY_TIME_CRITICAL on Windows (starves 6-core RHI pools);
        // ABOVE_NORMAL wakes cleanly every ~8.33 ms for ~2 us of timestamp work.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
        if (!gdi) {
            gdi = LoadLibraryW(L"gdi32.dll");
        }
        using OpenFn = LONG(APIENTRY*)(KmtOpenFromHdc*);
        using WaitFn = LONG(APIENTRY*)(const KmtWaitVblank*);
        using CloseFn = LONG(APIENTRY*)(const KmtClose*);
        const auto open_fn =
            gdi ? reinterpret_cast<OpenFn>(
                      reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc")))
                : nullptr;
        const auto wait_fn =
            gdi ? reinterpret_cast<WaitFn>(reinterpret_cast<void*>(
                      GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent")))
                : nullptr;
        const auto close_fn =
            gdi ? reinterpret_cast<CloseFn>(
                      reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTCloseAdapter")))
                : nullptr;
        if (!open_fn || !wait_fn || !close_fn) {
            std::printf("Presenter: D3DKMT VBlank API unavailable; VBlank phase lock disabled\n");
            return;
        }

        HMONITOR mon = nullptr;
        KmtOpenFromHdc opened_info{};
        bool opened = false;
        std::uint64_t prev_ns = 0;
        double smoothed_period = 0.0;
        std::uint32_t samples = 0;
        std::uint32_t fails = 0;
        bool logged_ready = false;

        while (!stop_requested.load(std::memory_order_acquire)) {
            if (!opened || (samples & 255u) == 0u) {
                HMONITOR cur_mon =
                    MonitorFromWindow(static_cast<HWND>(target_hwnd), MONITOR_DEFAULTTOPRIMARY);
                if (!opened || cur_mon != mon) {
                    if (opened) {
                        const KmtClose cl{opened_info.adapter};
                        close_fn(&cl);
                        opened = false;
                    }
                    MONITORINFOEXW mi{};
                    mi.cbSize = sizeof(mi);
                    HDC dc = GetMonitorInfoW(cur_mon, &mi)
                                 ? CreateDCW(mi.szDevice, nullptr, nullptr, nullptr)
                                 : nullptr;
                    opened_info = KmtOpenFromHdc{};
                    opened_info.hdc = dc;
                    opened = (dc != nullptr) && (open_fn(&opened_info) == 0);
                    if (dc) {
                        DeleteDC(dc);
                    }
                    mon = cur_mon;
                    smoothed_period = 0.0;
                    prev_ns = 0;
                    samples = 0;
                    if (!opened) {
                        period_ns.store(0, std::memory_order_relaxed);
                        std::printf(
                            "Presenter: D3DKMT adapter open failed; VBlank phase lock disabled\n");
                        return;
                    }
                }
            }

            const KmtWaitVblank w{opened_info.adapter, 0u, opened_info.source};
            if (wait_fn(&w) != 0) {
                if (++fails > 100u) {
                    period_ns.store(0, std::memory_order_relaxed);
                    break;
                }
                Sleep(5);
                continue;
            }
            fails = 0;
            const std::uint64_t now_ns = BbFrameRate::NowMonotonicNs();
            if (prev_ns != 0ull && now_ns > prev_ns) {
                const double d = static_cast<double>(now_ns - prev_ns);
                if (smoothed_period == 0.0) {
                    smoothed_period = d;
                } else if (d < smoothed_period * 1.5) {
                    smoothed_period += (d - smoothed_period) * 0.02;
                }
                ++samples;
                if (samples > 60u) {
                    period_ns.store(static_cast<std::uint64_t>(smoothed_period),
                                    std::memory_order_relaxed);
                    if (!logged_ready) {
                        logged_ready = true;
                        std::printf(
                            "Presenter: D3DKMT VBlank phase watch active (%.3f ms / %.2f Hz, "
                            "BB_PRESENT_VBLANK_LOCK=0 to disable)\n",
                            smoothed_period / 1e6,
                            smoothed_period > 0.0 ? (1e9 / smoothed_period) : 0.0);
                    }
                }
                if (samples > 120u && (samples & 31u) == 0u &&
                    !vrr_detected.load(std::memory_order_relaxed)) {
                    const int hz = BbSettings::MonitorRefreshHz();
                    if (hz >= 30 && smoothed_period > (1e9 / static_cast<double>(hz)) * 1.08) {
                        vrr_detected.store(true, std::memory_order_relaxed);
                        std::printf(
                            "Presenter: VRR/FreeSync detected (avg VBlank %.3f ms vs %d Hz); "
                            "VBlank phase lock disabled\n",
                            smoothed_period / 1e6, hz);
                    }
                }
            }
            prev_ns = now_ns;
            last_vblank_ns.store(now_ns, std::memory_order_relaxed);
        }

        if (opened) {
            const KmtClose cl{opened_info.adapter};
            close_fn(&cl);
        }
    }

    void* target_hwnd = nullptr;
    std::atomic<bool> started{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> vrr_detected{false};
    std::atomic<std::uint64_t> last_vblank_ns{0};
    std::atomic<std::uint64_t> period_ns{0};
    std::thread worker;
#endif
};

} // namespace Vulkan

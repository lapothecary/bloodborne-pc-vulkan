// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_runtime.h
//
// Zero-TLS runtime bridge for 1-to-1 decompiled PS4 CPU 1 hot-path functions
// (AdhocDraw/GXPool, GraphicsStep, LocationStep, MenuMan/Scaleform, Havok,
// MoveMapStep/WorldChrMan/hkbWorld/LuaEvent).
// ============================================================================
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <x86intrin.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#include "common/types.h"
#include "game_engine/game_engine_registry.h"

namespace BbGameEngine {

/// Guest `eboot.bin` runtime base address (set once in `PatchImage`).
extern std::uintptr_t g_ge_image_base;
#if defined(_WIN32)
extern std::uint32_t g_ge_win32_tls_teb_offset;
#endif
extern std::atomic<int> g_ge_mode_fast;
extern std::atomic<bool> g_ge_deep_xray;

/// Resolves an unslid PS4 `eboot.bin` VMA to a live host address.
[[gnu::always_inline]] inline std::uintptr_t ResolveVma(std::uintptr_t vma) noexcept {
    return g_ge_image_base + vma;
}

template <typename T>
[[gnu::always_inline]] inline T* GuestPtr(std::uintptr_t vma) noexcept {
    return reinterpret_cast<T*>(g_ge_image_base + vma);
}

template <typename FnPtr>
[[gnu::always_inline]] inline FnPtr ResolveFn(std::uintptr_t vma) noexcept {
    return reinterpret_cast<FnPtr>(g_ge_image_base + vma);
}

/// Fast relaxed check for Mode 2 (`NativeOpt`) inside dual-path C++20 functions.
[[gnu::always_inline]] inline bool NativeOptActive() noexcept {
    return g_ge_mode_fast.load(std::memory_order_relaxed) ==
           static_cast<int>(GameEngineMode::NativeOpt);
}

/// Fast relaxed check for `BB_MAIN_XRAY=1` deep per-module telemetry sampling.
[[gnu::always_inline]] inline bool DeepXRayEnabled() noexcept {
    return g_ge_deep_xray.load(std::memory_order_relaxed);
}

/// Cross-platform monotonic nanosecond clock for spin timeouts and `BB_MAIN_XRAY=1` profiling.
[[gnu::always_inline]] inline std::uint64_t NowNs() noexcept {
#if defined(_WIN32)
    static const double kTicksToNs = []() noexcept -> double {
        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? (1e9 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    LARGE_INTEGER cnt{};
    ::QueryPerformanceCounter(&cnt);
    return static_cast<std::uint64_t>(static_cast<double>(cnt.QuadPart) * kTicksToNs);
#else
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}

/// Reads the guest Orbis TLS base (`fs:0x0` on PS4 -> `gs:0x0` on Linux `bbport`,
/// `gs:[teb_off]` on Windows `bbport`). Uses zero host `thread_local` storage (`+0 B` `PT_TLS`).
[[gnu::always_inline]] inline std::uintptr_t GuestTlsBase() noexcept {
#if defined(_WIN32)
    std::uintptr_t tcb = 0;
    const std::uintptr_t off = static_cast<std::uintptr_t>(g_ge_win32_tls_teb_offset);
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(tcb) : "r"(off));
    return tcb;
#elif defined(__x86_64__)
    std::uintptr_t tcb = 0;
    __asm__ volatile("movq %%gs:0x0, %0" : "=r"(tcb));
    return tcb;
#else
    return 0;
#endif
}

/// Resolves a PS4 GOT `TPOFF64` slot to the current thread's guest TLS variable address.
template <typename T>
[[gnu::always_inline]] inline T* GuestTlsSlot(std::uintptr_t got_vma) noexcept {
    const std::int64_t tpoff = *reinterpret_cast<const std::int64_t*>(ResolveVma(got_vma));
    return reinterpret_cast<T*>(static_cast<std::int64_t>(GuestTlsBase()) + tpoff);
}

} // namespace BbGameEngine

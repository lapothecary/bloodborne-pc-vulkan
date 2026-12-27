// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <thread>

#include "common/types.h"

namespace BbAvPlayer {

// Sealed C++20 layout of Bloodborne's `MvAudioPlayRunnable` (embedded at `MoviePlayer + 0x118`)
// verified statically against `eboot.bin`:
// - `MoviePlayer::StartMovie` (`0x28fe1b4`): `lea r15, [rbx+0x118]`, calls `0x2900220`
// - `MvAudioPlayRunnable::Init` (`0x2900220..0x29002a0`): stores `av_handle` at `+0x20`, sets
//   `state1` (`+0x10 + 0x08 = +0x18`) = 1 via `0x263a2d0`
// - `MvAudioPlayRunnable::Run` (`0x290041a..0x2900423`): sets `state1` (`+0x18`) = 2 via `0x263a2d0`
// - `MoviePlayer::OnStateReady` (`0x28ffe1a..0x28ffe2b`): reads `state1` via `0x29002b0` ->
//   `0x263a1b0` (`mov r14d, [rbx+0x8]`) and aborts with `movie_state = 3` unless `state1 == 2`.
struct BbMovieAudioPlayRunnable {
    const void* vtable;
    void* allocator;
    u64 state1_lock_hdr;
    u32 state1;
    u32 state1_pad;
    void* av_handle;
};
static_assert(offsetof(BbMovieAudioPlayRunnable, allocator) == 0x08);
static_assert(offsetof(BbMovieAudioPlayRunnable, state1) == 0x18);
static_assert(offsetof(BbMovieAudioPlayRunnable, av_handle) == 0x20);
static_assert(sizeof(BbMovieAudioPlayRunnable) == 0x28);

// Sealed C++20 layout of Bloodborne's `MoviePlayer` (`AvPlayerEventReplacement::object_ptr`,
// `eboot.bin 0x28fdd3c`, `0x28fdedc`, `0x28fdf38`, `0x28fe1b4`, `0x28fe21e`, `0x28fe24c`):
// - `+0x008`: `movie_state` (0 before StartMovie completes, 1 at end of StartMovie `0x28fe24c`,
//   2 on OnStateReady success `0x28ffe56`, 3 on OnStateReady abort `0x28ff6d0`)
// - `+0x098`: `av_handle` (Player* returned by `sceAvPlayerInit` at `0x28fdf38`)
// - `+0x110`: `audio_thread` (`DLThread*` for `"Mv_AudioPlayThread"` stored at `0x28fe21e`)
// - `+0x118`: inline `BbMovieAudioPlayRunnable` (`state1` at `+0x130`, `av_handle` at `+0x138`)
// - `+0x2dd`: `initialized_flag` (1 after `MoviePlayer::Init` at `0x28fdd3c`)
struct BbMoviePlayerLayout {
    const void* vtable;
    u32 movie_state;
    u8 pad0[0x98 - 0x0c];
    void* av_handle;
    u8 pad1[0x110 - 0xa0];
    void* audio_thread;
    BbMovieAudioPlayRunnable audio_runnable;
    u8 pad2[0x2dd - (0x118 + sizeof(BbMovieAudioPlayRunnable))];
    u8 initialized_flag;
    u8 pad3[2];
};
static_assert(offsetof(BbMoviePlayerLayout, movie_state) == 0x008);
static_assert(offsetof(BbMoviePlayerLayout, av_handle) == 0x098);
static_assert(offsetof(BbMoviePlayerLayout, audio_thread) == 0x110);
static_assert(offsetof(BbMoviePlayerLayout, audio_runnable) == 0x118);
static_assert(offsetof(BbMoviePlayerLayout, audio_runnable) +
                  offsetof(BbMovieAudioPlayRunnable, state1) ==
              0x130);
static_assert(offsetof(BbMoviePlayerLayout, audio_runnable) +
                  offsetof(BbMovieAudioPlayRunnable, av_handle) ==
              0x138);
static_assert(offsetof(BbMoviePlayerLayout, initialized_flag) == 0x2dd);

inline constexpr u32 kMovieAudioStateRunning = 2u;

enum class MovieAudioWaitStatus : u8 {
    Ready = 0,
    Aborted = 1,
    TimedOut = 2,
    FallbackComplete = 3,
};

struct MovieAudioWaitResult {
    MovieAudioWaitStatus status = MovieAudioWaitStatus::Aborted;
    u32 waited_ms = 0;
    u32 last_movie_state = 0;
    u32 last_audio_state1 = 0;
};

[[nodiscard]] inline const char* MovieAudioWaitStatusName(MovieAudioWaitStatus s) noexcept {
    switch (s) {
    case MovieAudioWaitStatus::Ready:
        return "ready";
    case MovieAudioWaitStatus::Aborted:
        return "aborted";
    case MovieAudioWaitStatus::TimedOut:
        return "timed_out";
    case MovieAudioWaitStatus::FallbackComplete:
        return "fallback";
    }
    return "unknown";
}

[[nodiscard]] inline bool MatchesBbMoviePlayerSignature(const void* object_ptr,
                                                        const void* expected_av_handle) noexcept {
    if (!object_ptr || !expected_av_handle) {
        return false;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(object_ptr);
    if (addr < 0x10000ULL || (addr & 7u) != 0u) {
        return false;
    }
    const auto* mp = static_cast<const BbMoviePlayerLayout*>(object_ptr);
    void* const handle = __atomic_load_n(&mp->av_handle, __ATOMIC_ACQUIRE);
    const u8 init_flag = __atomic_load_n(&mp->initialized_flag, __ATOMIC_ACQUIRE);
    return handle == expected_av_handle && init_flag == 1u;
}

/// Deterministically waits until Bloodborne's `MoviePlayer::StartMovie` (`0x28fe24c`) has
/// published `movie_state != 0` and `Mv_AudioPlayThread` (`0x2900423`) has entered
/// `MvAudioPlayRunnable::Run` (`state1 == 2`, `audio_runnable.av_handle == expected_av_handle`).
/// Falls back to a bounded interruptible wait if `object_ptr` does not match `MoviePlayer`.
template <typename AbortFn>
[[nodiscard]] inline MovieAudioWaitResult WaitForMoviePlayerAudioReady(
    const void* object_ptr, const void* expected_av_handle, std::stop_token stop,
    AbortFn&& should_abort, u32 max_wait_ms = 500u, u32 fallback_wait_ms = 100u,
    u32 poll_step_ms = 2u) {
    const auto t0 = std::chrono::steady_clock::now();
    const u32 step_ms = std::max(poll_step_ms, 1u);
    const auto elapsed_ms = [&]() -> u32 {
        return static_cast<u32>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count());
    };

    if (!MatchesBbMoviePlayerSignature(object_ptr, expected_av_handle)) {
        while (true) {
            if (stop.stop_requested() || should_abort()) {
                return {MovieAudioWaitStatus::Aborted, elapsed_ms(), 0u, 0u};
            }
            const u32 el = elapsed_ms();
            if (el >= fallback_wait_ms) {
                return {MovieAudioWaitStatus::FallbackComplete, el, 0u, 0u};
            }
            std::this_thread::sleep_for(
                std::chrono::milliseconds(std::min(step_ms, fallback_wait_ms - el)));
        }
    }

    const auto* mp = static_cast<const BbMoviePlayerLayout*>(object_ptr);
    u32 last_movie_state = 0u;
    u32 last_audio_state1 = 0u;
    while (true) {
        if (stop.stop_requested() || should_abort()) {
            return {MovieAudioWaitStatus::Aborted, elapsed_ms(), last_movie_state,
                    last_audio_state1};
        }
        last_movie_state = __atomic_load_n(&mp->movie_state, __ATOMIC_ACQUIRE);
        last_audio_state1 = __atomic_load_n(&mp->audio_runnable.state1, __ATOMIC_ACQUIRE);
        void* const audio_handle = __atomic_load_n(&mp->audio_runnable.av_handle, __ATOMIC_ACQUIRE);
        if (last_movie_state != 0u && audio_handle == expected_av_handle &&
            last_audio_state1 == kMovieAudioStateRunning) {
            return {MovieAudioWaitStatus::Ready, elapsed_ms(), last_movie_state, last_audio_state1};
        }
        const u32 el = elapsed_ms();
        if (el >= max_wait_ms) {
            return {MovieAudioWaitStatus::TimedOut, el, last_movie_state, last_audio_state1};
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds(std::min(step_ms, max_wait_ms - el)));
    }
}

} // namespace BbAvPlayer

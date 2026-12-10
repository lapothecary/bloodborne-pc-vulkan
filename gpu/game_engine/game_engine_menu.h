// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_menu.h
//
// Module 03 (`03_MenuAndMisc`):
//   Stage 3 Batch 1 — 4 functions (5,174 B PS4 ASM):
//     0x017692f0 (3,750 B) MenuMan_Update
//     0x01f62e30 (  551 B) Scaleform_EnqueueMovieUpdates
//     0x016d86e0 (  357 B) ActionButtonMan_Update
//     0x02016300 (  516 B) MenuOsk_Update
//   Stage 3 Batch 2 — 4 functions (1,882 B PS4 ASM, seals 100% of kVmaSfMutex):
//     0x01f59150 (  375 B) Scaleform_DisplayMovie
//     0x01f58670 (  677 B) Scaleform_MovieDtor
//     0x01f62ae0 (  557 B) Scaleform_CreateMovie
//     0x01f62d10 (  273 B) Scaleform_DestroyMovie
// ============================================================================
#pragma once

#include <cstdint>

#include "common/types.h"

namespace BbGameEngine {

/// 1/64-frame sampled telemetry for `MenuMan` (`0x017692f0`) sub-phases & Scaleform enqueue.
/// Zero static TLS (`+0 B PT_TLS`).
struct Stage3MenuXRaySnapshot {
    std::uint64_t samples = 0;
    std::uint64_t s2016_ns = 0;    // 0x02016300 MenuOsk_Update
    std::uint64_t s1baf_ns = 0;    // 0x01baf8c0 MenuCtrl update
    std::uint64_t s1cd9_ns = 0;    // 0x01cd9800 HUD/ActionButton core
    std::uint64_t s16d8_ns = 0;    // 0x016d86e0 ActionButtonMan_Update
    std::uint64_t s16dc_ns = 0;    // 0x016dccf0 Status/Floating UI update
    std::uint64_t s1f62_ns = 0;    // 0x01f62e30 Scaleform_EnqueueMovieUpdates
    std::uint64_t sf_mtx_ns = 0;   // 0x207ee90(kVmaSfMutex) lock wait inside 0x01f62e30
    std::uint64_t sf_sync_ns = 0;  // 0x01bf7c20 sync advance path inside 0x01f62e30
    std::uint64_t sf_push_ns = 0;  // 0x020320b0 async push path inside 0x01f62e30
    std::uint64_t misc_ns = 0;     // Dialog/HP/Area/DamageBuf work inside MenuMan
    std::uint64_t sf_movies = 0;   // Scaleform movies enqueued per sampled frame
};

/// Atomically reads & resets Stage 3 Menu X-Ray accumulators since the last snapshot.
Stage3MenuXRaySnapshot ConsumeStage3MenuXRaySnapshot() noexcept;

/// True when all 5 `kVmaSfMutex` (`0x5594200`) runtime holders (`[76]` + `[83..86]`)
/// are simultaneously active (bisection-safe guard so Mode 2 RW-lock never mixes
/// with raw guest `pthread_mutex` holders).
void SetScaleformRwLockEligible(bool eligible) noexcept;

extern "C" {

void PS4_SYSV_ABI GameEngine_MenuMan_Update(void* menu_man, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_EnqueueMovieUpdates(void* sf_obj, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_ActionButtonMan_Update(void* act_man) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_MenuOsk_Update(void* osk_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_DisplayMovie(void* movie_disp) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_MovieDtor(void* movie_disp) noexcept;
void* PS4_SYSV_ABI GameEngine_Scaleform_CreateMovie(void* sf_obj, void* load_info) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_DestroyMovie(void* sf_obj, void* movie) noexcept;

} // extern "C"

} // namespace BbGameEngine

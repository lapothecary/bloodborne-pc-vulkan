// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_havok.h
//
// Module 04 (`04_ClothAndHavokWorld`):
//   Stage 4 Batch 1 — 7 Havok Cloth glue functions (713 B PS4 ASM):
//     0x17f9d90 (135 B) HavokCloth_PreCM
//     0x17f9e20 (129 B) HavokCloth_PostCM
//     0x17f9f00 ( 90 B) HavokCloth_FinishWait
//     0x159da40 ( 28 B) ClothModelIns_Thread
//     0x0fd3520 ( 87 B) ClothMgr_Pre (Mode 2: single-thread fast path on Fixed-30 interp frames)
//     0x0fd3580 ( 49 B) ClothMgr_Post
//     0x0fd55a0 (195 B) ClothWorld_PostStep
// ============================================================================
#pragma once

#include <cstdint>

#include "common/types.h"

namespace BbGameEngine {

struct Stage4ClothXRaySnapshot {
    std::uint64_t samples = 0;
    std::uint64_t pre_ns = 0;
    std::uint64_t post_ns = 0;
    std::uint64_t wait_ns = 0;
    std::uint64_t st_frames = 0;
    std::uint64_t mt_frames = 0;
    // Stage 4 Batch 2: HavokWorldUpdate_Pre (0x17f99d0) 1/64-sampled breakdown
    std::uint64_t hw_samples = 0;
    std::uint64_t hw_17fd_ns = 0;
    std::uint64_t hw_1806_ns = 0;
    std::uint64_t hw_disp_ns = 0;
    std::uint64_t hw_1e42_ns = 0;
    std::uint64_t hw_b5a2_ns = 0;
    std::uint64_t hw_b5b1_ns = 0;
};

Stage4ClothXRaySnapshot ConsumeStage4ClothXRaySnapshot() noexcept;

extern "C" {

void PS4_SYSV_ABI GameEngine_HavokCloth_PreCM(void* task, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_HavokCloth_PostCM(void* task, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_HavokCloth_FinishWait(void* task, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_ClothModelIns_Thread(void* obj, void* a2, void* a3, void* a4,
                                                  void* a5, void* a6) noexcept;
void PS4_SYSV_ABI GameEngine_ClothMgr_Pre(void* cloth_mgr, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_ClothMgr_Post(void* cloth_mgr) noexcept;
void PS4_SYSV_ABI GameEngine_ClothWorld_PostStep(void* cloth_world) noexcept;
void PS4_SYSV_ABI GameEngine_HavokWorldUpdate_Pre(void* havok_man) noexcept;

} // extern "C"

} // namespace BbGameEngine

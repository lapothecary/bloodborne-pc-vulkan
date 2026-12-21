// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Stability & Crash-Guard Hooks (C++20)
// File: gpu/game_engine/game_engine_stability.h
//
// Batch C (C1-C3):
//   - C1 (0x00dab3a0): FMOD Ex 4.44.50 master sound group ring UAF crash fix
//   - C2 (0x01067f60): GX dynamic vertex pool ctx+0x120 clobber & entry leak fix
//   - C3 (0x01bf7c20 / 0x01f58e50 / 0x0012d5e0 / 0x0012df80 / 0x00084c20 /
//         0x023d6a80): Scaleform 4 HUD movie-lock race, null-layout guard,
//         propagate-list destrand/restrand, and FontHandle HashSet::RemoveAlt fix
// ============================================================================
#pragma once

#include <cstdint>
#include "common/types.h"

namespace BbGameEngine {

// C3 helper: register Scaleform movie wrapper pointer.
void ScaleformNoteMovieWrapper(const void* wrapper) noexcept;

extern "C" {

// C1: FMOD Ex 4.44.50 MemPool::free (0x00dab3a0) sound-group ring UAF guard.
void PS4_SYSV_ABI GameEngine_FmodMemPool_Free(void* pool, void* ptr, const char* file,
                                              int line) noexcept;

// C2: GX dynamic vertex frame pool borrow (0x01067f60) stack-local entry & leak fix.
std::int64_t PS4_SYSV_ABI GameEngine_GxFramePool_Borrow(std::uint8_t* ctx,
                                                        std::int64_t arg2) noexcept;

// C3: Scaleform 4 HUD movie-lock + null-layout guard + FontSet fix.
void PS4_SYSV_ABI GameEngine_Scaleform_AdvanceJob(void* wrapper, void* arg2, std::uint32_t a3,
                                                  std::uint32_t a4) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_HudUpdate(void* item, void* state, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_TextUpdateTransform(std::uint8_t* node, void* root_ctx,
                                                           void* data, void* transform_args,
                                                           std::uint32_t flags) noexcept;
void PS4_SYSV_ABI GameEngine_Scaleform_TextHandleChanges(std::uint8_t* node, void* root_ctx,
                                                         std::uint32_t change_flags) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_Scaleform_ContextCapture(std::uint8_t* ctx) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_Scaleform_FontSetRemoveAlt(
    std::uint8_t** set_ptr, std::uint64_t* key_handle_ptr) noexcept;

} // extern "C"

} // namespace BbGameEngine

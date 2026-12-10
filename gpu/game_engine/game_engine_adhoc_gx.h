// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_adhoc_gx.h
//
// Stage 1 — Module `01_AdhocAndGxPool`:
//   Batch 1 (6 functions, 3,732 B ASM):
//     - 0x0ec4ec0 (  474 B) ScenePass_Execute (100% of AdhocDraw)
//     - 0x0ec7470 (  677 B) GXCmdQueue_ReplayRange (hot worker bytecode replay)
//     - 0x294a400 (  214 B) ParTask_294a400 (chunk draw worker wrapper)
//     - 0x29487b0 (  153 B) ParTask_29487b0 (parallel pass-element worker)
//     - 0x0e58310 (  556 B) MatParamBuf_InitPerWorker (Site 1: [6] -> dynamic)
//     - 0x23824f0 (1,658 B) DebugDrawCtx_InitPerWorker (Site 3: [6] -> dynamic)
//   Batch 2 (6 functions, 1,234 B ASM + Site 2 16-worker expansion):
//     - 0x0ec7c90 (  196 B) GXCmdQueue_ExecCmd (vtable+0x28 bytecode dispatcher)
//     - 0x0ec7f50 (   20 B) GXCmdQueue_Op1_SetLayerStage
//     - 0x0ec7f70 (   58 B) GXCmdQueue_Op2_SetCameraCtx
//     - 0x228c920 (  498 B) GXDrawBucketMap_EnsureKey (case 0xF8 mutex -> lock-free L1 bitmap)
//     - 0x228cf20 (  176 B) GXSceneQueue_FlushDeferredFree
//     - 0x228c310 (  286 B) GXDrawBucketMap_ClearFrame (resets L1 bitmap)
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "common/types.h"

namespace BbGameEngine {

extern "C" {

void PS4_SYSV_ABI GameEngine_ScenePass_Execute(u8* self, void** pp_ctx, std::uint32_t arg2) noexcept;
void PS4_SYSV_ABI GameEngine_GXCmdQueue_ReplayRange(u8* self, u8* render_ctx, std::uint32_t start,
                                                 std::uint32_t end, std::uint32_t flags) noexcept;
void PS4_SYSV_ABI GameEngine_ParTask_294a400(u8* cb, const std::int32_t* range,
                                          std::uint32_t worker_id) noexcept;
void PS4_SYSV_ABI GameEngine_ParTask_29487b0(u8* cb, const std::int32_t* range) noexcept;
void PS4_SYSV_ABI GameEngine_MatParamBuf_InitPerWorker(u8* self) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_DebugDrawCtx_InitPerWorker(u8* self) noexcept;

std::uint8_t PS4_SYSV_ABI GameEngine_GXCmdQueue_ExecCmd(u8* self, u8* render_ctx, std::uint32_t op,
                                                     const void* payload,
                                                     std::size_t payload_len) noexcept;
void PS4_SYSV_ABI GameEngine_GXCmdQueue_Op1_SetLayerStage(u8* render_ctx,
                                                       const std::uint16_t* payload) noexcept;
void PS4_SYSV_ABI GameEngine_GXCmdQueue_Op2_SetCameraCtx(u8* render_ctx, const void* payload) noexcept;
void PS4_SYSV_ABI GameEngine_GXDrawBucketMap_EnsureKey(u8* mgr, std::uint32_t sort_key,
                                                    u8* render_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_GXSceneQueue_FlushDeferredFree(u8* mgr) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_GXDrawBucketMap_ClearFrame(u8* mgr) noexcept;

} // extern "C"

} // namespace BbGameEngine

// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_gfx_loc.h
//
// Module 02 (`02_GraphicsAndLocation`):
//   Stage 2 Batch 1 — 12 functions (3,098 B PS4 ASM):
//     0x1d3ebb0 ( 73 B) SprjFD4LocationStep::STEP_Update
//     0x1d3de40 (379 B) SprjFD4Location::Update
//     0x1d3d610 (291 B) LocQueue_Pop
//     0x1d3d410 (509 B) LocQueue_Clear
//     0x1d9b340 ( 98 B) SprjGraphicsStep::STEP_Update
//     0x1d972e0 (164 B) GraphicsStep_UpdateMain
//     0x221b8c0 (685 B) GXEnvManager_Update
//     0x0e30ec0 (103 B) GXDeferredQueue_FlushAll
//     0x10180b0 ( 57 B) GfxSub_10180b0
//     0x1da21a0 (283 B) GfxList_1da21a0_Update
//     0x1f77bd0 (415 B) GfxMan2_1f77bd0_Update
//     0x0e9fbd0 ( 24 B) GfxEnv_ClampMaxFloat
//   Stage 2 Batch 2 — 5 functions (770 B PS4 ASM):
//     0x1d38a00 (  1 B) LocObj_Vtbl18_Noop
//     0x1d38a10 (  9 B) LocObj_Vtbl20_SyncPose
//     0x06c4f20 (398 B) HkaPose_SyncModelSpace (100% of LocationStep Q1; FMA3 + AVX2 8-bone skip)
//     0x222d240 (181 B) GfxEnv_Sub222d240 (hoisted gx_dev camera lookup)
//     0x22327b0 (181 B) GfxEnv_Sub22327b0 (hoisted gx_dev camera lookup)
//   Stage 2 Batch 3 — 6 functions (1,794 B PS4 ASM — 80% of LocationStep Q1):
//     0x06c4f00 (  25 B) HkaPose_SyncAndGetModelPose
//     0x1d38ca0 ( 327 B) LocHkaPose_ExtractMat3x4 (Mode 2: inline FMA3 QsTransform -> 3x4)
//     0x1d2d110 (  92 B) LocNode_Vtbl18_UpdateParent (0x53a0eb0 +0x18)
//     0x1d2d620 (  39 B) LocNode_Vtbl20_ExtractMat (0x53a0eb0 +0x20)
//     0x1d37340 ( 186 B) LocSkin_Vtbl18_UpdateParents (0x53a1500 +0x18)
//     0x1d37400 (1125 B) LocSkin_Vtbl20_UploadBonesAndAabb (0x53a1500 +0x20; zero-alloc stack)
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "common/types.h"

namespace BbGameEngine {

/// 1/64-frame sampled sub-phase telemetry for Stage 2 (`LocationStep` + `GraphicsStep`).
/// Zero static TLS; updated only on the game main thread (`T0`) and snapshotted every 15 s
/// by the HUD telemetry logger.
struct Stage2LocVtblBucket {
    std::uint64_t vtable = 0;
    std::uint64_t items = 0;
    std::uint64_t ns = 0;
};

struct Stage2XRaySnapshot {
    static constexpr std::size_t kMaxLocVtbls = 8;
    std::uint64_t loc_samples = 0;
    std::uint64_t loc_q1_ns = 0;
    std::uint64_t loc_q1_items = 0;
    std::uint64_t loc_q1_hot_vtable = 0;
    Stage2LocVtblBucket loc_q1_vtbls[kMaxLocVtbls]{};
    std::uint64_t loc_bones_tot = 0;
    std::uint64_t loc_bones_dirty = 0;
    std::uint64_t loc_eb0_parent_vtbl = 0;
    std::uint64_t loc_rag_parent_vtbl = 0;
    std::uint64_t loc_rag_ext_ns = 0;
    std::uint64_t loc_rag_sync_ns = 0;
    std::uint64_t loc_q2_ns = 0;
    std::uint64_t loc_q2_items = 0;
    std::uint64_t loc_q2_hot_vtable = 0;

    std::uint64_t gfx_samples = 0;
    std::uint64_t gfx_timer_ns = 0;       // 0x0e464d0
    std::uint64_t gfx_gparam_ns = 0;      // 0x21842b0
    std::uint64_t gfx_env10_ns = 0;       // 0x223ea40
    std::uint64_t gfx_l22e0_ns = 0;       // 0x22e0860 loop
    std::uint64_t gfx_l22e0_cnt = 0;
    std::uint64_t gfx_le92a_ns = 0;       // 0x0e92a40 loop
    std::uint64_t gfx_le92a_cnt = 0;
    std::uint64_t gfx_s222d_ns = 0;       // 0x222d240 + 0x22327b0
    std::uint64_t gfx_le720_ns = 0;       // 0x0e720c0 loop
    std::uint64_t gfx_le720_cnt = 0;
    std::uint64_t gfx_s226a_ns = 0;       // 0x226a0d0 + 0x0e9fbd0 loop
    std::uint64_t gfx_defq_ns = 0;        // 0x0e30ec0
    std::uint64_t gfx_defq_skips = 0;     // Mode 2 lockless capacity skips
    std::uint64_t gfx_sub1018_ns = 0;     // 0x10180b0 (0x1062990 + 0x231c900)
    std::uint64_t gfx_sub1062_ns = 0;     // 0x1062990
    std::uint64_t gfx_sub231c_ns = 0;     // 0x231c900
    std::uint64_t gfx_list1da2_ns = 0;    // 0x1da21a0
    std::uint64_t gfx_list1da2_cnt = 0;
    std::uint64_t gfx_m2_list_ns = 0;     // 0x1f77bd0 -> 0x1f73850 loop
    std::uint64_t gfx_m2_list_cnt = 0;
    std::uint64_t gfx_m2_1f6e_ns = 0;     // 0x1f77bd0 -> 0x1f6e000
    std::uint64_t gfx_m2_vt40_ns = 0;     // 0x1f77bd0 -> [man+0x70] vt+0x40
    std::uint64_t gfx_m2_vt40_vtable = 0; // vtable of [man+0x70] (SFX engine)
};

/// Atomically reads & resets the Stage 2 X-Ray accumulators since the last snapshot.
Stage2XRaySnapshot ConsumeStage2XRaySnapshot() noexcept;

extern "C" {

void PS4_SYSV_ABI GameEngine_LocationStep_StepUpdate(void* step, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_Location_Update(void* loc, void* step_arg) noexcept;
void* PS4_SYSV_ABI GameEngine_LocQueue_Pop(void* queue) noexcept;
void PS4_SYSV_ABI GameEngine_LocQueue_Clear(void* queue) noexcept;

void PS4_SYSV_ABI GameEngine_GraphicsStep_StepUpdate(void* step, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_GraphicsStep_UpdateMain(void* gfx_man, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_GXEnvManager_Update(void* env, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_GXDeferredQueue_FlushAll(void* arr) noexcept;
void PS4_SYSV_ABI GameEngine_GfxSub_10180b0(void* obj, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_GfxList_1da21a0_Update(void* list_obj, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_GfxMan2_1f77bd0_Update(void* man, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_GfxEnv_ClampMaxFloat(void* obj, float dt) noexcept;

void PS4_SYSV_ABI GameEngine_LocObj_Vtbl18_Noop(void* obj, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_LocObj_Vtbl20_SyncPose(void* obj, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_HkaPose_SyncModelSpace(void* pose) noexcept;
void PS4_SYSV_ABI GameEngine_GfxEnv_Sub222d240(void* obj, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_GfxEnv_Sub22327b0(void* obj, float dt) noexcept;

void* PS4_SYSV_ABI GameEngine_HkaPose_SyncAndGetModelPose(void* pose) noexcept;
std::uint32_t PS4_SYSV_ABI GameEngine_LocHkaPose_ExtractMat3x4(void* loc_pose, void* out_buf,
                                               std::uint32_t count, std::uint32_t start) noexcept;
void PS4_SYSV_ABI GameEngine_LocNode_Vtbl18_UpdateParent(void* node, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_LocNode_Vtbl20_ExtractMat(void* node, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_LocSkin_Vtbl18_UpdateParents(void* skin, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_LocSkin_Vtbl20_UploadBonesAndAabb(void* skin, void* step_arg) noexcept;

void PS4_SYSV_ABI GameEngine_LocRagdoll_Vtbl18_UpdateParent(void* ragdoll, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_LocRagdoll_Vtbl20_SyncPose(void* ragdoll, void* step_arg) noexcept;
std::uint32_t PS4_SYSV_ABI GameEngine_LocRagdoll_Vtbl40_CopyMats(void* ragdoll, void* dst, std::uint32_t count,
                                                 std::uint32_t start) noexcept;
std::uint32_t PS4_SYSV_ABI GameEngine_LocWorldMul_Vtbl40_ExtractMat(void* loc_mul, void* out_buf,
                                                    std::uint32_t count,
                                                    std::uint32_t start) noexcept;

} // extern "C"

} // namespace BbGameEngine

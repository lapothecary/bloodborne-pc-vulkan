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
//   Batch 3 (3 functions, 3,895 B ASM — zero-alloc instanced draw + inline subclass ExecCmd):
//     - 0x225d020 (  210 B) InstancedDraw_Emit (eliminates TLSF scratch alloc/free)
//     - 0x225d410 (3,569 B) InstancedDraw_SortAndEmit (eliminates per-draw std::map RB-tree)
//     - 0x22d1990 (  116 B) GXCmdQueueSub_ExecCmd (retail subclass vtbl[+0x28], inlined in 0x0ec7470)
//   Batch 5 (5 functions, 5,464 B ASM — 4 inline Park-Miller bank lookups + instanced draw record):
//     - 0x22e7140 (  764 B) LightBank_Lookup (eliminates 2-4x libc ldiv per instance/draw)
//     - 0x22d9ea0 (  732 B) FogBank_Lookup
//     - 0x221eaa0 (  732 B) EnvBankA_Lookup
//     - 0x2236c40 (  732 B) EnvBankB_Lookup
//     - 0x2254a10 (2,504 B) InstancedDraw_RecordPass (stack inst/bone buffers + sub-phase X-Ray)
//   Batch 6 (4 functions, 10,133 B ASM — zero-alloc fused tiled local lights):
//     - 0x0ea4290 (   46 B) TileLightGrid_Ctor
//     - 0x0ea4360 (  161 B) TileLightGrid_Dtor
//     - 0x0ea4410 (4,634 B) TileLightGrid_BuildFrustumTiles (stack frustum planes, BAC-CAB math)
//     - 0x22b4660 (5,292 B) LocalLight_DrawTileRect (fused zero-heap-alloc tile loop + empty skip)
//   Batch 7 (4 functions, 6,588 B ASM — EnvProbe zero-ldiv + ModelDraw env/lighting CBs + SFX dispatch):
//     - 0x0e2e460 (  548 B) EnvProbeMap_Lookup (eliminates 1-3x libc ldiv per instance/model)
//     - 0x2253970 (4,131 B) ModelDraw_UpdateEnvAndLightingCBs (eliminates duplicate LightBank lookups)
//     - 0x0f16a90 (  950 B) SfxDrawCtx_Init (eliminates overlapping memset/pre-zero)
//     - 0x0f1cc90 (  959 B) SfxDraw_Dispatch (live X-Ray of SFX renderer vtbl[+0x10] target VMA)
// ============================================================================
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "common/types.h"

namespace BbGameEngine {

struct Cmd294XRayRow {
    std::uint64_t tag = 0;
    std::uint64_t cycles = 0;
    std::uint64_t calls = 0;
};

struct Cmd294XRaySnapshot {
    static constexpr std::size_t kMaxRows = 256u;
    std::array<Cmd294XRayRow, kMaxRows> rows{};
    std::size_t count = 0;
};

Cmd294XRaySnapshot ConsumeCmd294XRaySnapshot() noexcept;
bool Cmd294XRayEnabled() noexcept;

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

void PS4_SYSV_ABI GameEngine_InstancedDraw_Emit(u8* render_ctx, u8* pkt) noexcept;
void PS4_SYSV_ABI GameEngine_InstancedDraw_SortAndEmit(u8* render_ctx, u8* pkt,
                                                       void** scratch_out) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_GXCmdQueueSub_ExecCmd(u8* self, u8* render_ctx,
                                                           std::uint32_t op, const void* payload,
                                                           std::size_t payload_len) noexcept;
void* PS4_SYSV_ABI GameEngine_LightBank_Lookup(u8* host, const std::uint32_t* key_pair) noexcept;
void* PS4_SYSV_ABI GameEngine_FogBank_Lookup(u8* host, const std::uint32_t* key_pair) noexcept;
void* PS4_SYSV_ABI GameEngine_EnvBankA_Lookup(u8* host, const std::uint32_t* key_pair) noexcept;
void* PS4_SYSV_ABI GameEngine_EnvBankB_Lookup(u8* host, const std::uint32_t* key_pair) noexcept;
void PS4_SYSV_ABI GameEngine_InstancedDraw_RecordPass(u8* render_ctx, u8* model_res, void* arg_rdx,
                                                      void** items, std::uint32_t count,
                                                      u8* param) noexcept;
void PS4_SYSV_ABI GameEngine_TileLightGrid_Ctor(u8* self, void* alloc) noexcept;
void PS4_SYSV_ABI GameEngine_TileLightGrid_Dtor(u8* self) noexcept;
void PS4_SYSV_ABI GameEngine_TileLightGrid_BuildFrustumTiles(u8* self, void** lights,
                                                             std::uint32_t light_count, u8* cam,
                                                             const std::uint32_t* tile_size,
                                                             const std::int32_t* rect) noexcept;
void PS4_SYSV_ABI GameEngine_LocalLight_DrawTileRect(u8* pass_ctx, u8* job_desc) noexcept;
void PS4_SYSV_ABI GameEngine_RecordXRaySample(std::uint64_t tag, std::uint64_t cycles) noexcept;
void* PS4_SYSV_ABI GameEngine_EnvProbeMap_Lookup(u8* map_obj, const std::uint64_t* key_ptr) noexcept;
void PS4_SYSV_ABI GameEngine_ModelDraw_UpdateEnvAndLightingCBs(std::uint32_t inst_idx, u8* draw_obj,
                                                               u8* render_ctx, u8* pass_state,
                                                               u8* item, u8* param,
                                                               std::uint32_t arg6,
                                                               u8* out_inst_row,
                                                               u8* out_bone_dst) noexcept;
void PS4_SYSV_ABI GameEngine_SfxDrawCtx_Init(u8* self, void* cmd_ctx, void* gnm_ctx,
                                             void* ctx_slot, void* r13_e8,
                                             void* sfx_renderer) noexcept;
void PS4_SYSV_ABI GameEngine_SfxDraw_Dispatch(u8* pass_ctx, u8* sfx_renderer, u8* pkt) noexcept;
void PS4_SYSV_ABI GameEngine_InstancedDraw_EmitSingle(u8* render_ctx, u8* pkt) noexcept;
void PS4_SYSV_ABI GameEngine_GXCmdQueue_PreparePassState(u8* self, u8* render_ctx, u8* state_cache,
                                                         std::uint32_t sort_key,
                                                         std::uint8_t skip_flag) noexcept;
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketA(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept;
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketB(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept;
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketC(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept;
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketD(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept;
void PS4_SYSV_ABI GameEngine_SfxRenderer_Draw(u8* self, u8* sfx_ctx, u8* draw_item,
                                              void* user_data) noexcept;
void PS4_SYSV_ABI GameEngine_SfxRenderer_DrawEvalParams(u8* sub_obj, u8* sfx_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_Material_EvalAnimParamSlot(u8* slot, u8* draw_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_Material_UpdateAnimParams(u8* anim_holder, u8* draw_ctx) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_Material_Bind(u8* mat, std::uint32_t sub_mat_id,
                                                   u8* draw_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_WorldModelNode_EmitToPass(u8* entity, u8* pass_ctx) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_Material_BindTexturesOvr(u8* tex_list, u8* draw_ctx,
                                                              u8* ovr) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_Material_BindTextures(u8* tex_list, u8* draw_ctx) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_Material_BindShadersAndStates(u8* mat, void* ctx10,
                                                                   std::uint32_t sub_mat_id,
                                                                   u8* draw_ctx) noexcept;
std::size_t PS4_SYSV_ABI GameEngine_GXLinearBuf_Avail(const u8* buf, std::uint32_t align) noexcept;
u8* PS4_SYSV_ABI GameEngine_GXLinearBuf_Alloc(u8* buf, std::size_t bytes,
                                              std::uint32_t align) noexcept;
u8* PS4_SYSV_ABI GameEngine_GXCmdStream_AllocCmd(u8* stream, std::uint32_t op,
                                                 std::uint32_t payload_bytes,
                                                 std::size_t align) noexcept;
void PS4_SYSV_ABI GameEngine_GXCmdQueue_PushOp3(u8* pass_ctx, void* obj,
                                                const void* arg16) noexcept;
void PS4_SYSV_ABI GameEngine_InstancingManager_AddInstance(u8* inst_mgr, void* item_ptr) noexcept;
void PS4_SYSV_ABI GameEngine_Material_ApplyParamOverridesAndBind(u8* self, void* mat_cb,
                                                                 u8* ovr_set,
                                                                 const void* mat_name) noexcept;
void PS4_SYSV_ABI GameEngine_MapModelObj_EmitToPass(u8* self, u8* pass_ctx,
                                                    u8* draw_item_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_SingleModelDraw_Op3(u8* self, u8* pass_ctx,
                                                 const u8* cmd_payload) noexcept;
void PS4_SYSV_ABI GameEngine_RenderPassCtx_ApplyPassState(u8* dst, const u8* src) noexcept;
void PS4_SYSV_ABI GameEngine_RenderPassCtx_CopyBase(u8* dst, const u8* src) noexcept;
void PS4_SYSV_ABI GameEngine_RenderPassCtx_ResetStateDirty(u8* dst, const u8* src) noexcept;
void PS4_SYSV_ABI GameEngine_SfxRendererB_Draw(u8* self, u8* sfx_ctx, u8* draw_item) noexcept;
void PS4_SYSV_ABI GameEngine_ShadowCubeFace_BlitAndBlur_Op4(u8* pass_ctx, u8* cube_desc,
                                                            std::uint32_t face_idx) noexcept;
void PS4_SYSV_ABI GameEngine_GXMaterialCB_UploadAndBind(u8* self, u8* cmd_ctx,
                                                        std::uint32_t vs_slot,
                                                        std::uint32_t ps_slot,
                                                        std::uint32_t gs_slot) noexcept;
void PS4_SYSV_ABI GameEngine_Material_BindShaderProgram(u8* perm, u8* cmd_ctx) noexcept;
void PS4_SYSV_ABI GameEngine_ModelDraw_FilterAndDispatch(u8* obj, u8* pass_ctx, const u8* flags2,
                                                         u8* draw_param_src, u8* draw_item_ctx,
                                                         const float* sphere, float depth_bias,
                                                         u8* emit_params, u8* model_res,
                                                         u8* skin_cache) noexcept;
void PS4_SYSV_ABI GameEngine_ModelDraw_EmitBuckets(u8* obj, u8* pass_ctx, const void* buckets,
                                                   std::uint32_t bucket_count, const float* sphere,
                                                   void* bundle, float depth_bias) noexcept;
std::uint64_t PS4_SYSV_ABI GameEngine_LightEnvTable_FindOrInsert(u8* self, const u8* p0,
                                                                 const u8* p1, const u8* p2,
                                                                 const u8* p3, float f0,
                                                                 float f1) noexcept;
void PS4_SYSV_ABI GameEngine_SfxParticleMesh_Draw(u8* self, u8* sfx_ctx, u8* draw_item,
                                                  void* user_data) noexcept;

} // extern "C"

} // namespace BbGameEngine

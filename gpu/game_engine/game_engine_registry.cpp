// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_registry.cpp
//
// Non-destructive Zydis trampoline & W^X live-dispatch harness supporting up to
// 1,024 carved CPU 1 functions with instant A/B toggling (Stock / 1:1 Parity /
// NativeOpt), module filtering, and index-range bisection.
// ============================================================================

#include "game_engine/game_engine_registry.h"

#include <Zydis/Zydis.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

#include "../../dantelion_gx/include/gx_adhoc_opt.h"
#include "bb_golden_engine.h"
#include "bbport_guest_code_hooks.h"
#include "game_engine/game_engine_adhoc_gx.h"
#include "game_engine/game_engine_gfx_loc.h"
#include "game_engine/game_engine_havok.h"
#include "game_engine/game_engine_highfps.h"
#include "game_engine/game_engine_menu.h"
#include "game_engine/game_engine_movemap.h"
#include "game_engine/game_engine_runtime.h"
#include "game_engine/game_engine_stability.h"

#if defined(_WIN32)
extern "C" int bb_guest_tls_slot(void) noexcept;
#endif

namespace BbGameEngine {

std::uintptr_t g_ge_image_base = 0;
#if defined(_WIN32)
std::uint32_t g_ge_win32_tls_teb_offset = 0x1480u;
#endif
std::atomic<int> g_ge_mode_fast{0};
std::atomic<bool> g_ge_deep_xray{false};

namespace {

constexpr std::size_t kMaxEntries = 1024u;

// Registered CPU 1 native C++20 entries (populated in modular verified batches).
const GameEngineEntry kEntriesStorage[] = {
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 1 — 6 functions, 3,732 B)
    {0x0ec4ec0ULL,  474u, reinterpret_cast<void*>(&GameEngine_ScenePass_Execute),           "ScenePass_Execute",           "01_AdhocAndGxPool", true},
    {0x0ec7470ULL,  677u, reinterpret_cast<void*>(&GameEngine_GXCmdQueue_ReplayRange),      "GXCmdQueue_ReplayRange",      "01_AdhocAndGxPool", true},
    {0x294a400ULL,  214u, reinterpret_cast<void*>(&GameEngine_ParTask_294a400),             "ParTask_294a400",             "01_AdhocAndGxPool", true},
    {0x29487b0ULL,  153u, reinterpret_cast<void*>(&GameEngine_ParTask_29487b0),             "ParTask_29487b0",             "01_AdhocAndGxPool", true},
    {0x0e58310ULL,  556u, reinterpret_cast<void*>(&GameEngine_MatParamBuf_InitPerWorker),   "MatParamBuf_InitPerWorker",   "01_AdhocAndGxPool", true},
    {0x23824f0ULL, 1658u, reinterpret_cast<void*>(&GameEngine_DebugDrawCtx_InitPerWorker),  "DebugDrawCtx_InitPerWorker",  "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 2 — 6 functions, 1,234 B)
    {0x0ec7c90ULL,  196u, reinterpret_cast<void*>(&GameEngine_GXCmdQueue_ExecCmd),          "GXCmdQueue_ExecCmd",          "01_AdhocAndGxPool", true},
    {0x0ec7f50ULL,   20u, reinterpret_cast<void*>(&GameEngine_GXCmdQueue_Op1_SetLayerStage),"GXCmdQueue_Op1_SetLayerStage","01_AdhocAndGxPool", true},
    {0x0ec7f70ULL,   58u, reinterpret_cast<void*>(&GameEngine_GXCmdQueue_Op2_SetCameraCtx), "GXCmdQueue_Op2_SetCameraCtx", "01_AdhocAndGxPool", true},
    {0x228c920ULL,  498u, reinterpret_cast<void*>(&GameEngine_GXDrawBucketMap_EnsureKey),   "GXDrawBucketMap_EnsureKey",   "01_AdhocAndGxPool", true},
    {0x228cf20ULL,  176u, reinterpret_cast<void*>(&GameEngine_GXSceneQueue_FlushDeferredFree),"GXSceneQueue_FlushDeferredFree","01_AdhocAndGxPool", true},
    {0x228c310ULL,  286u, reinterpret_cast<void*>(&GameEngine_GXDrawBucketMap_ClearFrame),  "GXDrawBucketMap_ClearFrame",  "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 3 — 3 functions, 3,895 B)
    {0x225d020ULL,  210u, reinterpret_cast<void*>(&GameEngine_InstancedDraw_Emit),          "InstancedDraw_Emit",          "01_AdhocAndGxPool", true},
    {0x225d410ULL, 3569u, reinterpret_cast<void*>(&GameEngine_InstancedDraw_SortAndEmit),   "InstancedDraw_SortAndEmit",   "01_AdhocAndGxPool", true},
    {0x22d1990ULL,  116u, reinterpret_cast<void*>(&GameEngine_GXCmdQueueSub_ExecCmd),       "GXCmdQueueSub_ExecCmd",       "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 5 — 5 functions, 5,464 B)
    {0x22e7140ULL,  764u, reinterpret_cast<void*>(&GameEngine_LightBank_Lookup),            "LightBank_Lookup",            "01_AdhocAndGxPool", true},
    {0x22d9ea0ULL,  732u, reinterpret_cast<void*>(&GameEngine_FogBank_Lookup),              "FogBank_Lookup",              "01_AdhocAndGxPool", true},
    {0x221eaa0ULL,  732u, reinterpret_cast<void*>(&GameEngine_EnvBankA_Lookup),             "EnvBankA_Lookup",             "01_AdhocAndGxPool", true},
    {0x2236c40ULL,  732u, reinterpret_cast<void*>(&GameEngine_EnvBankB_Lookup),             "EnvBankB_Lookup",             "01_AdhocAndGxPool", true},
    {0x2254a10ULL, 2504u, reinterpret_cast<void*>(&GameEngine_InstancedDraw_RecordPass),    "InstancedDraw_RecordPass",    "01_AdhocAndGxPool", true},
    // Module 02: GraphicsStep & LocationStep (Stage 2 Batch 1 — 12 functions, 3,098 B)
    {0x1d3ebb0ULL,   73u, reinterpret_cast<void*>(&GameEngine_LocationStep_StepUpdate),     "LocationStep_StepUpdate",     "02_GraphicsAndLocation", true},
    {0x1d3d610ULL,  291u, reinterpret_cast<void*>(&GameEngine_LocQueue_Pop),                "LocQueue_Pop",                "02_GraphicsAndLocation", true},
    {0x1d3d410ULL,  509u, reinterpret_cast<void*>(&GameEngine_LocQueue_Clear),              "LocQueue_Clear",              "02_GraphicsAndLocation", true},
    {0x1d3de40ULL,  379u, reinterpret_cast<void*>(&GameEngine_Location_Update),             "Location_Update",             "02_GraphicsAndLocation", true},
    {0x1d9b340ULL,   98u, reinterpret_cast<void*>(&GameEngine_GraphicsStep_StepUpdate),     "GraphicsStep_StepUpdate",     "02_GraphicsAndLocation", true},
    {0x1d972e0ULL,  164u, reinterpret_cast<void*>(&GameEngine_GraphicsStep_UpdateMain),     "GraphicsStep_UpdateMain",     "02_GraphicsAndLocation", true},
    {0x221b8c0ULL,  685u, reinterpret_cast<void*>(&GameEngine_GXEnvManager_Update),         "GXEnvManager_Update",         "02_GraphicsAndLocation", true},
    {0x0e30ec0ULL,  103u, reinterpret_cast<void*>(&GameEngine_GXDeferredQueue_FlushAll),    "GXDeferredQueue_FlushAll",    "02_GraphicsAndLocation", true},
    {0x10180b0ULL,   57u, reinterpret_cast<void*>(&GameEngine_GfxSub_10180b0),              "GfxSub_10180b0",              "02_GraphicsAndLocation", true},
    {0x1da21a0ULL,  283u, reinterpret_cast<void*>(&GameEngine_GfxList_1da21a0_Update),      "GfxList_1da21a0_Update",      "02_GraphicsAndLocation", true},
    {0x1f77bd0ULL,  415u, reinterpret_cast<void*>(&GameEngine_GfxMan2_1f77bd0_Update),      "GfxMan2_1f77bd0_Update",      "02_GraphicsAndLocation", true},
    {0x0e9fbd0ULL,   24u, reinterpret_cast<void*>(&GameEngine_GfxEnv_ClampMaxFloat),        "GfxEnv_ClampMaxFloat",        "02_GraphicsAndLocation", true},
    // Module 02: GraphicsStep & LocationStep (Stage 2 Batch 2 — 5 functions, 770 B)
    // Note: 0x1d38a00 (1 B ret) and 0x1d38a10 (9 B thunk) are too small for a 14 B detour,
    // so detour_guest_entry=false; they are devirtualized directly inside Location_Update (0x1d3de40).
    {0x1d38a00ULL,    1u, reinterpret_cast<void*>(&GameEngine_LocObj_Vtbl18_Noop),          "LocObj_Vtbl18_Noop",          "02_GraphicsAndLocation", false},
    {0x1d38a10ULL,    9u, reinterpret_cast<void*>(&GameEngine_LocObj_Vtbl20_SyncPose),      "LocObj_Vtbl20_SyncPose",      "02_GraphicsAndLocation", false},
    {0x06c4f20ULL,  398u, reinterpret_cast<void*>(&GameEngine_HkaPose_SyncModelSpace),      "HkaPose_SyncModelSpace",      "02_GraphicsAndLocation", true},
    {0x222d240ULL,  181u, reinterpret_cast<void*>(&GameEngine_GfxEnv_Sub222d240),           "GfxEnv_Sub222d240",           "02_GraphicsAndLocation", true},
    {0x22327b0ULL,  181u, reinterpret_cast<void*>(&GameEngine_GfxEnv_Sub22327b0),           "GfxEnv_Sub22327b0",           "02_GraphicsAndLocation", true},
    // Module 04: Havok Cloth & Havok World (Stage 4 Batch 1 — 7 functions, 713 B)
    {0x17f9d90ULL,  135u, reinterpret_cast<void*>(&GameEngine_HavokCloth_PreCM),            "HavokCloth_PreCM",            "04_ClothAndHavokWorld", true},
    {0x17f9e20ULL,  129u, reinterpret_cast<void*>(&GameEngine_HavokCloth_PostCM),           "HavokCloth_PostCM",           "04_ClothAndHavokWorld", true},
    {0x17f9f00ULL,   90u, reinterpret_cast<void*>(&GameEngine_HavokCloth_FinishWait),       "HavokCloth_FinishWait",       "04_ClothAndHavokWorld", true},
    {0x159da40ULL,   28u, reinterpret_cast<void*>(&GameEngine_ClothModelIns_Thread),        "ClothModelIns_Thread",        "04_ClothAndHavokWorld", true},
    {0x0fd3520ULL,   87u, reinterpret_cast<void*>(&GameEngine_ClothMgr_Pre),                "ClothMgr_Pre",                "04_ClothAndHavokWorld", true},
    {0x0fd3580ULL,   49u, reinterpret_cast<void*>(&GameEngine_ClothMgr_Post),               "ClothMgr_Post",               "04_ClothAndHavokWorld", true},
    {0x0fd55a0ULL,  195u, reinterpret_cast<void*>(&GameEngine_ClothWorld_PostStep),         "ClothWorld_PostStep",         "04_ClothAndHavokWorld", true},
    // Module 02: GraphicsStep & LocationStep (Stage 2 Batch 3 — 6 functions, 1,794 B)
    {0x06c4f00ULL,   25u, reinterpret_cast<void*>(&GameEngine_HkaPose_SyncAndGetModelPose), "HkaPose_SyncAndGetModelPose","02_GraphicsAndLocation", true},
    {0x1d38ca0ULL,  327u, reinterpret_cast<void*>(&GameEngine_LocHkaPose_ExtractMat3x4),    "LocHkaPose_ExtractMat3x4",    "02_GraphicsAndLocation", true},
    {0x1d2d110ULL,   92u, reinterpret_cast<void*>(&GameEngine_LocNode_Vtbl18_UpdateParent), "LocNode_Vtbl18_UpdateParent", "02_GraphicsAndLocation", true},
    {0x1d2d620ULL,   39u, reinterpret_cast<void*>(&GameEngine_LocNode_Vtbl20_ExtractMat),   "LocNode_Vtbl20_ExtractMat",   "02_GraphicsAndLocation", true},
    {0x1d37340ULL,  186u, reinterpret_cast<void*>(&GameEngine_LocSkin_Vtbl18_UpdateParents),"LocSkin_Vtbl18_UpdateParents","02_GraphicsAndLocation", true},
    {0x1d37400ULL, 1125u, reinterpret_cast<void*>(&GameEngine_LocSkin_Vtbl20_UploadBonesAndAabb),"LocSkin_Vtbl20_UploadBonesAndAabb","02_GraphicsAndLocation", true},
    // Module 05: MoveMapStep, Havok ThreadPool & WorldChrMan (Stage 5 Batch 1 — 13 functions, 3,646 B)
    {0x0423810ULL,   98u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_AddThread),         "HkCpuJobThreadPool_AddThread",         "05_MoveMapAndWorldChr", true},
    {0x0423880ULL,   68u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_RemoveThread),      "HkCpuJobThreadPool_RemoveThread",      "05_MoveMapAndWorldChr", true},
    {0x04238d0ULL,   94u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_ProcessWorkLoad),   "HkCpuJobThreadPool_ProcessWorkLoad",   "05_MoveMapAndWorldChr", true},
    {0x0423930ULL,   94u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_ProcessAllJobs),    "HkCpuJobThreadPool_ProcessAllJobs",    "05_MoveMapAndWorldChr", true},
    {0x04239a0ULL,  110u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_ProcessJobQueue),   "HkCpuJobThreadPool_ProcessJobQueue",   "05_MoveMapAndWorldChr", true},
    {0x0423a20ULL,   88u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_WaitForCompletion), "HkCpuJobThreadPool_WaitForCompletion", "05_MoveMapAndWorldChr", true},
    {0x04234b0ULL,  261u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_WorkerLoop),        "HkCpuJobThreadPool_WorkerLoop",        "05_MoveMapAndWorldChr", true},
    {0x0423610ULL,  491u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_Dtor),              "HkCpuJobThreadPool_Dtor",              "05_MoveMapAndWorldChr", true},
    {0x0423b70ULL,  246u, reinterpret_cast<void*>(&GameEngine_HkCpuJobThreadPool_SetNumThreads),     "HkCpuJobThreadPool_SetNumThreads",     "05_MoveMapAndWorldChr", true},
    {0x094be20ULL,  299u, reinterpret_cast<void*>(&GameEngine_HkbWorld_PreCharUpdate),               "HkbWorld_PreCharUpdate",               "05_MoveMapAndWorldChr", true},
    {0x094d040ULL,  744u, reinterpret_cast<void*>(&GameEngine_HkbWorld_AddNextJobs),                 "HkbWorld_AddNextJobs",                 "05_MoveMapAndWorldChr", true},
    {0x094c490ULL,  518u, reinterpret_cast<void*>(&GameEngine_HkbWorld_StepMultithreaded),           "HkbWorld_StepMultithreaded",           "05_MoveMapAndWorldChr", true},
    {0x154a680ULL,  263u, reinterpret_cast<void*>(&GameEngine_LuaEvent_Update),                      "LuaEvent_Update",                      "05_MoveMapAndWorldChr", true},
    // Module 02: GraphicsStep & LocationStep (Stage 2 Batch 4 — 0x53a14a0 LocRagdoll, 3 funcs, 613 B)
    {0x1d36a90ULL,   92u, reinterpret_cast<void*>(&GameEngine_LocRagdoll_Vtbl18_UpdateParent),       "LocRagdoll_Vtbl18_UpdateParent",       "02_GraphicsAndLocation", true},
    {0x1d36af0ULL,  453u, reinterpret_cast<void*>(&GameEngine_LocRagdoll_Vtbl20_SyncPose),           "LocRagdoll_Vtbl20_SyncPose",           "02_GraphicsAndLocation", true},
    {0x1d36e50ULL,   68u, reinterpret_cast<void*>(&GameEngine_LocRagdoll_Vtbl40_CopyMats),           "LocRagdoll_Vtbl40_CopyMats",           "02_GraphicsAndLocation", true},
    // Module 05: MoveMapStep (Stage 5 Batch 2 — LuaEvent core callee, 1 func, 337 B)
    {0x1312ff0ULL,  337u, reinterpret_cast<void*>(&GameEngine_LuaEvent_Sub1312ff0),                  "LuaEvent_Sub1312ff0",                  "05_MoveMapAndWorldChr", true},
    // Module 05: MoveMapStep (Stage 5 Batch 3 — hkbWorld Post & EMEVD core, 4 funcs, 1,028 B)
    {0x094ae30ULL,  659u, reinterpret_cast<void*>(&GameEngine_HkbWorld_PostPlugins),                 "HkbWorld_PostPlugins",                 "05_MoveMapAndWorldChr", true},
    {0x09923e0ULL,   74u, reinterpret_cast<void*>(&GameEngine_HkbWorld_StepPluginList),              "HkbWorld_StepPluginList",              "05_MoveMapAndWorldChr", true},
    {0x12ee1f0ULL,   15u, reinterpret_cast<void*>(&GameEngine_EmevdEvent_UpdateThunk),               "EmevdEvent_UpdateThunk",               "05_MoveMapAndWorldChr", true},
    {0x12ec380ULL,  280u, reinterpret_cast<void*>(&GameEngine_EmevdEvent_EvalCondGroups),            "EmevdEvent_EvalCondGroups",            "05_MoveMapAndWorldChr", true},
    // Module 04: Havok World (Stage 4 Batch 2 — HavokWorldUpdate_Pre, 1 func, 780 B)
    {0x17f99d0ULL,  780u, reinterpret_cast<void*>(&GameEngine_HavokWorldUpdate_Pre),                 "HavokWorldUpdate_Pre",                 "04_ClothAndHavokWorld", true},
    // Module 05: MoveMapStep & ThreadSync (Stage 5 Batch 4 — 6 hkbSceneModifiers + DLBinaryEvent, 8 funcs, 2,144 B)
    {0x0991dd0ULL,  316u, reinterpret_cast<void*>(&GameEngine_HkbSceneMod_Ragdoll),                  "HkbSceneMod_Ragdoll",                  "05_MoveMapAndWorldChr", true},
    {0x0991f40ULL,  403u, reinterpret_cast<void*>(&GameEngine_HkbSceneMod_CharCtrl),                 "HkbSceneMod_CharCtrl",                 "05_MoveMapAndWorldChr", true},
    {0x09920e0ULL,  201u, reinterpret_cast<void*>(&GameEngine_HkbSceneMod_FootIk),                   "HkbSceneMod_FootIk",                   "05_MoveMapAndWorldChr", true},
    {0x09921b0ULL,  179u, reinterpret_cast<void*>(&GameEngine_HkbSceneMod_HandIk),                   "HkbSceneMod_HandIk",                   "05_MoveMapAndWorldChr", true},
    {0x0992270ULL,  182u, reinterpret_cast<void*>(&GameEngine_HkbSceneMod_HandIkFixup),              "HkbSceneMod_HandIkFixup",              "05_MoveMapAndWorldChr", true},
    {0x0992330ULL,  168u, reinterpret_cast<void*>(&GameEngine_HkbSceneMod_Docking),                  "HkbSceneMod_Docking",                  "05_MoveMapAndWorldChr", true},
    {0x207e780ULL,  366u, reinterpret_cast<void*>(&GameEngine_DLBinaryEvent_Set),                    "DLBinaryEvent_Set",                    "05_MoveMapAndWorldChr", true},
    {0x207e8f0ULL,  329u, reinterpret_cast<void*>(&GameEngine_DLBinaryEvent_Wait),                   "DLBinaryEvent_Wait",                   "05_MoveMapAndWorldChr", true},
    // Module 02: GraphicsStep & LocationStep (Stage 2 Batch 5 — 0x53a1770 LocWorldMul, 1 func, 485 B)
    {0x1d3ae20ULL,  485u, reinterpret_cast<void*>(&GameEngine_LocWorldMul_Vtbl40_ExtractMat),        "LocWorldMul_Vtbl40_ExtractMat",        "02_GraphicsAndLocation", true},
    // Module 05: MoveMapStep & ThreadSync (Stage 5 Batch 6 — DLTaskWorkerPool helper drain, 2 funcs, 665 B)
    {0x2032200ULL,  215u, reinterpret_cast<void*>(&GameEngine_DLTaskWorkerPool_FlushAndWake),        "DLTaskWorkerPool_FlushAndWake",        "05_MoveMapAndWorldChr", true},
    {0x2032370ULL,  450u, reinterpret_cast<void*>(&GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask),"DLTaskWorkerPool_PopAndExecuteOneTask","05_MoveMapAndWorldChr", true},
    // Module 03: MenuMan, ActionButton & Scaleform Enqueue (Stage 3 Batch 1 — 4 funcs, 5,174 B)
    {0x17692f0ULL, 3750u, reinterpret_cast<void*>(&GameEngine_MenuMan_Update),                       "MenuMan_Update",                       "03_MenuAndMisc", true},
    {0x1f62e30ULL,  551u, reinterpret_cast<void*>(&GameEngine_Scaleform_EnqueueMovieUpdates),        "Scaleform_EnqueueMovieUpdates",        "03_MenuAndMisc", true},
    {0x16d86e0ULL,  357u, reinterpret_cast<void*>(&GameEngine_ActionButtonMan_Update),               "ActionButtonMan_Update",               "03_MenuAndMisc", true},
    {0x2016300ULL,  516u, reinterpret_cast<void*>(&GameEngine_MenuOsk_Update),                       "MenuOsk_Update",                       "03_MenuAndMisc", true},
    // Module 05: MoveMapStep (EMEVD CondGroup + EventFlag L1 Cache + Havok Worker Scaling — 4 funcs, 469 B)
    {0x12ebca0ULL,   67u, reinterpret_cast<void*>(&GameEngine_EmevdCondGroup_Eval),                  "EmevdCondGroup_Eval",                  "05_MoveMapAndWorldChr", true},
    {0x041cba0ULL,   61u, reinterpret_cast<void*>(&GameEngine_HkHardwareInfo_Create),                "HkHardwareInfo_Create",                "05_MoveMapAndWorldChr", true},
    {0x17a7e00ULL,   94u, reinterpret_cast<void*>(&GameEngine_EmevdCond_EventFlag_Eval),             "EmevdCond_EventFlag_Eval",             "05_MoveMapAndWorldChr", true},
    {0x1399bf0ULL,  247u, reinterpret_cast<void*>(&GameEngine_EventFlagMan_GetFlag),                 "EventFlagMan_GetFlag",                 "05_MoveMapAndWorldChr", true},
    // Module 03: Scaleform RW-Lock Seal (Stage 3 Batch 2 — 4 funcs, 1,882 B, seals 100% of kVmaSfMutex)
    {0x1f59150ULL,  375u, reinterpret_cast<void*>(&GameEngine_Scaleform_DisplayMovie),               "Scaleform_DisplayMovie",               "03_MenuAndMisc", true},
    {0x1f58670ULL,  677u, reinterpret_cast<void*>(&GameEngine_Scaleform_MovieDtor),                  "Scaleform_MovieDtor",                  "03_MenuAndMisc", true},
    {0x1f62ae0ULL,  557u, reinterpret_cast<void*>(&GameEngine_Scaleform_CreateMovie),                "Scaleform_CreateMovie",                "03_MenuAndMisc", true},
    {0x1f62d10ULL,  273u, reinterpret_cast<void*>(&GameEngine_Scaleform_DestroyMovie),               "Scaleform_DestroyMovie",               "03_MenuAndMisc", true},
    // Module 05: MoveMapStep (EMEVD Top-3 Condition Evaluators + WorldChrMan_FindEntityById — 5 funcs, 1,286 B)
    {0x12ec5a0ULL,  191u, reinterpret_cast<void*>(&GameEngine_EmevdEvent_EvalCondGroupById),         "EmevdEvent_EvalCondGroupById",         "05_MoveMapAndWorldChr", true},
    {0x13c97a0ULL,  395u, reinterpret_cast<void*>(&GameEngine_WorldChrMan_FindEntityById),           "WorldChrMan_FindEntityById",           "05_MoveMapAndWorldChr", true},
    {0x17a5320ULL,  356u, reinterpret_cast<void*>(&GameEngine_EmevdCond_CondGroup_Eval),             "EmevdCond_CondGroup_Eval",             "05_MoveMapAndWorldChr", true},
    {0x17a3be0ULL,  112u, reinterpret_cast<void*>(&GameEngine_EmevdCond_EntityState_Eval),           "EmevdCond_EntityState_Eval",           "05_MoveMapAndWorldChr", true},
    {0x179c840ULL,  232u, reinterpret_cast<void*>(&GameEngine_EmevdCond_ChrAction_Eval),             "EmevdCond_ChrAction_Eval",             "05_MoveMapAndWorldChr", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 6 — Tiled Deferred Local Lights, 4 funcs, 10,133 B)
    // Note: 0x0ea4290 starts with a RIP-relative lea (non-relocatable 5 B prologue); called directly
    // from LocalLight_DrawTileRect (0x22b4660), so detour_guest_entry=false.
    {0x0ea4290ULL,   46u, reinterpret_cast<void*>(&GameEngine_TileLightGrid_Ctor),                   "TileLightGrid_Ctor",                   "01_AdhocAndGxPool", false},
    {0x0ea4360ULL,  161u, reinterpret_cast<void*>(&GameEngine_TileLightGrid_Dtor),                   "TileLightGrid_Dtor",                   "01_AdhocAndGxPool", true},
    {0x0ea4410ULL, 4634u, reinterpret_cast<void*>(&GameEngine_TileLightGrid_BuildFrustumTiles),      "TileLightGrid_BuildFrustumTiles",      "01_AdhocAndGxPool", true},
    {0x22b4660ULL, 5292u, reinterpret_cast<void*>(&GameEngine_LocalLight_DrawTileRect),              "LocalLight_DrawTileRect",              "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 7 — EnvProbe zero-ldiv, ModelDraw CBs & SFX dispatch, 4 funcs, 6,588 B)
    {0x0e2e460ULL,  548u, reinterpret_cast<void*>(&GameEngine_EnvProbeMap_Lookup),                   "EnvProbeMap_Lookup",                   "01_AdhocAndGxPool", true},
    {0x2253970ULL, 4131u, reinterpret_cast<void*>(&GameEngine_ModelDraw_UpdateEnvAndLightingCBs),    "ModelDraw_UpdateEnvAndLightingCBs",    "01_AdhocAndGxPool", true},
    {0x0f16a90ULL,  950u, reinterpret_cast<void*>(&GameEngine_SfxDrawCtx_Init),                      "SfxDrawCtx_Init",                      "01_AdhocAndGxPool", true},
    {0x0f1cc90ULL,  959u, reinterpret_cast<void*>(&GameEngine_SfxDraw_Dispatch),                     "SfxDraw_Dispatch",                     "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 8 — Single Instanced Emit, PassState Prep & 4 Tile-Light Draw Templates, 6 funcs, 10,816 B)
    {0x225c7a0ULL,  179u, reinterpret_cast<void*>(&GameEngine_InstancedDraw_EmitSingle),             "InstancedDraw_EmitSingle",             "01_AdhocAndGxPool", true},
    {0x22d1600ULL,  497u, reinterpret_cast<void*>(&GameEngine_GXCmdQueue_PreparePassState),          "GXCmdQueue_PreparePassState",          "01_AdhocAndGxPool", true},
    {0x22bc720ULL, 2535u, reinterpret_cast<void*>(&GameEngine_TileLight_DrawBucketA),                "TileLight_DrawBucketA",                "01_AdhocAndGxPool", true},
    {0x22bd110ULL, 2535u, reinterpret_cast<void*>(&GameEngine_TileLight_DrawBucketB),                "TileLight_DrawBucketB",                "01_AdhocAndGxPool", true},
    {0x22bdb00ULL, 2535u, reinterpret_cast<void*>(&GameEngine_TileLight_DrawBucketC),                "TileLight_DrawBucketC",                "01_AdhocAndGxPool", true},
    {0x22be4f0ULL, 2535u, reinterpret_cast<void*>(&GameEngine_TileLight_DrawBucketD),                "TileLight_DrawBucketD",                "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 9 — SFX Renderer Dispatch & Param Eval, 2 funcs, 544 B + Instancing Dead-CB Elision)
    {0x28ba4b0ULL,  228u, reinterpret_cast<void*>(&GameEngine_SfxRenderer_Draw),                     "SfxRenderer_Draw",                     "01_AdhocAndGxPool", true},
    {0x28bc5f0ULL,  316u, reinterpret_cast<void*>(&GameEngine_SfxRenderer_DrawEvalParams),           "SfxRenderer_DrawEvalParams",           "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 10 — Material_Bind & AnimParams, 3 funcs, 530 B + Zero-Alloc Native BVH Traverser)
    // Note: 0x0edfb60 has a short `js` at byte +4 (non-relocatable 5 B prologue); inlined into 0x0eddff0/0x0e571d0.
    {0x0edfb60ULL,   85u, reinterpret_cast<void*>(&GameEngine_Material_EvalAnimParamSlot),           "Material_EvalAnimParamSlot",           "01_AdhocAndGxPool", false},
    {0x0eddff0ULL,   90u, reinterpret_cast<void*>(&GameEngine_Material_UpdateAnimParams),            "Material_UpdateAnimParams",            "01_AdhocAndGxPool", true},
    {0x0e571d0ULL,  355u, reinterpret_cast<void*>(&GameEngine_Material_Bind),                        "Material_Bind",                        "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 11 — WorldModelNode EmitToPass & Material Tex/Shader Binders, 4 funcs, 4,271 B)
    {0x01d213b0ULL, 484u, reinterpret_cast<void*>(&GameEngine_WorldModelNode_EmitToPass),            "WorldModelNode_EmitToPass",            "01_AdhocAndGxPool", true},
    {0x0e557f0ULL, 1134u, reinterpret_cast<void*>(&GameEngine_Material_BindTexturesOvr),             "Material_BindTexturesOvr",             "01_AdhocAndGxPool", true},
    {0x0e553b0ULL, 1086u, reinterpret_cast<void*>(&GameEngine_Material_BindTextures),                "Material_BindTextures",                "01_AdhocAndGxPool", true},
    {0x0e573d0ULL, 1567u, reinterpret_cast<void*>(&GameEngine_Material_BindShadersAndStates),        "Material_BindShadersAndStates",        "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 12 — Scene Submission Core: Zero-Div GXCmdStream, PushOp3 & InstancingManager, 5 funcs, 1,489 B)
    {0x00e45620ULL,   34u, reinterpret_cast<void*>(&GameEngine_GXLinearBuf_Avail),                   "GXLinearBuf_Avail",                    "01_AdhocAndGxPool", true},
    {0x00e45560ULL,  190u, reinterpret_cast<void*>(&GameEngine_GXLinearBuf_Alloc),                   "GXLinearBuf_Alloc",                    "01_AdhocAndGxPool", true},
    {0x02289bb0ULL,  234u, reinterpret_cast<void*>(&GameEngine_GXCmdStream_AllocCmd),                "GXCmdStream_AllocCmd",                 "01_AdhocAndGxPool", true},
    {0x0228e6a0ULL,  253u, reinterpret_cast<void*>(&GameEngine_GXCmdQueue_PushOp3),                  "GXCmdQueue_PushOp3",                   "01_AdhocAndGxPool", true},
    {0x02259f10ULL,  778u, reinterpret_cast<void*>(&GameEngine_InstancingManager_AddInstance),       "InstancingManager_AddInstance",        "01_AdhocAndGxPool", true},
    // Phase 2 perf & stability hooks (DLAdaptiveMutex spin, inline EzCopy, polite GX flush_wait, CSMovieIns race fix)
    {0x020368c0ULL,  232u, reinterpret_cast<void*>(&GameEngine_DLAdaptiveMutex_Lock),                "DLAdaptiveMutex_Lock",                 "05_MoveMapAndWorldChr", true},
    {0x01fbde30ULL,  654u, reinterpret_cast<void*>(&GameEngine_EzCopy_ParallelCopy),                 "EzCopy_ParallelCopy",                  "05_MoveMapAndWorldChr", true},
    {0x011d7030ULL,  150u, reinterpret_cast<void*>(&GameEngine_GX_FlushWait),                        "GX_FlushWait",                         "01_AdhocAndGxPool", true},
    {0x028fe7c0ULL, 3634u, reinterpret_cast<void*>(&GameEngine_MoviePlayer_Draw),                    "MoviePlayer_Draw",                     "03_MenuAndMisc", true},
    {0x028fe2e0ULL,  821u, reinterpret_cast<void*>(&GameEngine_MoviePlayer_Close),                   "MoviePlayer_Close",                    "03_MenuAndMisc", true},
    // Phase 3 perf hooks (DS3 PC render-queue tail-run split + 30 Hz water interaction wave gate)
    {0x022d11d0ULL, 1072u, reinterpret_cast<void*>(&GameEngine_RenderQueue_Partition),               "RenderQueue_Partition",                "01_AdhocAndGxPool", true},
    {0x00ec7810ULL,  400u, reinterpret_cast<void*>(&GameEngine_RenderQueue_ParallelFor),             "RenderQueue_ParallelFor",              "01_AdhocAndGxPool", true},
    {0x02277780ULL, 1744u, reinterpret_cast<void*>(&GameEngine_Water_Update),                        "Water_Update",                         "01_AdhocAndGxPool", true},
    {0x02277e50ULL, 2207u, reinterpret_cast<void*>(&GameEngine_Water_Task),                          "Water_Task",                           "01_AdhocAndGxPool", true},
    // Batch C stability & crash-guard hooks (C1 FMOD ring UAF, C2 GX dynamic VB pool, C3 Scaleform lock/text/fontset)
    {0x00dab3a0ULL, 1136u, reinterpret_cast<void*>(&GameEngine_FmodMemPool_Free),                    "FmodMemPool_Free",                     "03_MenuAndMisc", true},
    {0x01067f60ULL,  340u, reinterpret_cast<void*>(&GameEngine_GxFramePool_Borrow),                  "GxFramePool_Borrow",                   "01_AdhocAndGxPool", true},
    {0x01f58e50ULL,  762u, reinterpret_cast<void*>(&GameEngine_Scaleform_AdvanceJob),                "Scaleform_AdvanceJob",                 "03_MenuAndMisc", true},
    {0x01bf7c20ULL, 3120u, reinterpret_cast<void*>(&GameEngine_Scaleform_HudUpdate),                 "Scaleform_HudUpdate",                  "03_MenuAndMisc", true},
    {0x0012d5e0ULL, 1440u, reinterpret_cast<void*>(&GameEngine_Scaleform_TextUpdateTransform),       "Scaleform_TextUpdateTransform",        "03_MenuAndMisc", true},
    {0x0012df80ULL,  256u, reinterpret_cast<void*>(&GameEngine_Scaleform_TextHandleChanges),         "Scaleform_TextHandleChanges",          "03_MenuAndMisc", true},
    {0x00084c20ULL, 1024u, reinterpret_cast<void*>(&GameEngine_Scaleform_ContextCapture),            "Scaleform_ContextCapture",             "03_MenuAndMisc", true},
    {0x023d6a80ULL,  544u, reinterpret_cast<void*>(&GameEngine_Scaleform_FontSetRemoveAlt),          "Scaleform_FontSetRemoveAlt",           "03_MenuAndMisc", true},
    // Batch D1 high-FPS parity & native memcpy pack (M4-2, M5-2, M5-3, M5-4, M5-5)
    {0x00ea25f0ULL,  240u, reinterpret_cast<void*>(&GameEngine_GxBlink_Update),                      "GxBlink_Update",                       "02_GraphicsAndLocation", true},
    {0x006e4600ULL,   83u, reinterpret_cast<void*>(&GameEngine_Ragdoll_Drive),                       "Ragdoll_Drive",                        "04_ClothAndHavokWorld", true},
    {0x0152c390ULL, 1440u, reinterpret_cast<void*>(&GameEngine_ReplayManipulator_Update),            "ReplayManipulator_Update",             "05_MoveMapAndWorldChr", true},
    {0x01529470ULL,  594u, reinterpret_cast<void*>(&GameEngine_ChrSync_Update),                      "ChrSync_Update",                       "05_MoveMapAndWorldChr", true},
    {0x02a89d10ULL,  512u, reinterpret_cast<void*>(&GameEngine_SfxWobbleA_Update),                   "SfxWobbleA_Update",                    "02_GraphicsAndLocation", true},
    {0x02a8e430ULL,  512u, reinterpret_cast<void*>(&GameEngine_SfxWobbleB_Update),                   "SfxWobbleB_Update",                    "02_GraphicsAndLocation", true},
    {0x02a896f0ULL,  512u, reinterpret_cast<void*>(&GameEngine_SfxWobbleFollow_Update),              "SfxWobbleFollow_Update",               "02_GraphicsAndLocation", true},
    {0x00f1e660ULL, 1024u, reinterpret_cast<void*>(&GameEngine_SfxLight_Update),                     "SfxLight_Update",                      "02_GraphicsAndLocation", true},
    {0x023174e0ULL,  512u, reinterpret_cast<void*>(&GameEngine_SfxWindReceivers_Update),             "SfxWindReceivers_Update",              "02_GraphicsAndLocation", true},
    {0x028bcf50ULL,  768u, reinterpret_cast<void*>(&GameEngine_SfxGxRecord_Update),                  "SfxGxRecord_Update",                   "01_AdhocAndGxPool", true},
    {0x0261a1b0ULL,  512u, reinterpret_cast<void*>(&GameEngine_FastMemcpy),                          "FastMemcpy",                           "05_MoveMapAndWorldChr", true},
    // Batch D3 snappy menu close (M6-8)
    {0x01ad7580ULL,  256u, reinterpret_cast<void*>(&GameEngine_Menu_StillFading),                    "Menu_StillFading",                     "03_MenuAndMisc", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 13 — Material Overrides, MapModelObj Emit & SingleModelDraw Op3, 3 funcs, 4,674 B)
    {0x00edca60ULL,  597u, reinterpret_cast<void*>(&GameEngine_Material_ApplyParamOverridesAndBind), "Material_ApplyParamOverridesAndBind",  "01_AdhocAndGxPool", true},
    {0x01d6f9d0ULL, 1805u, reinterpret_cast<void*>(&GameEngine_MapModelObj_EmitToPass),              "MapModelObj_EmitToPass",               "01_AdhocAndGxPool", true},
    {0x02250690ULL, 2272u, reinterpret_cast<void*>(&GameEngine_SingleModelDraw_Op3),                 "SingleModelDraw_Op3",                  "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 14 — RenderPassCtx ApplyPassState/CopyBase/ResetStateDirty, SfxRendererB & ShadowCubeFace Op4, 5 funcs, 4,823 B)
    {0x00ec8400ULL,  384u, reinterpret_cast<void*>(&GameEngine_RenderPassCtx_CopyBase),              "RenderPassCtx_CopyBase",               "01_AdhocAndGxPool", true},
    {0x0225f430ULL,  520u, reinterpret_cast<void*>(&GameEngine_RenderPassCtx_ResetStateDirty),       "RenderPassCtx_ResetStateDirty",        "01_AdhocAndGxPool", true},
    {0x022d32d0ULL, 3187u, reinterpret_cast<void*>(&GameEngine_RenderPassCtx_ApplyPassState),        "RenderPassCtx_ApplyPassState",         "01_AdhocAndGxPool", true},
    {0x028baa40ULL,  200u, reinterpret_cast<void*>(&GameEngine_SfxRendererB_Draw),                   "SfxRendererB_Draw",                    "01_AdhocAndGxPool", true},
    {0x022b6f00ULL,  532u, reinterpret_cast<void*>(&GameEngine_ShadowCubeFace_BlitAndBlur_Op4),      "ShadowCubeFace_BlitAndBlur_Op4",       "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 15 — Material CB Upload/Bind & Shader Program Binder, 2 funcs, 717 B)
    {0x00e4b0c0ULL,  407u, reinterpret_cast<void*>(&GameEngine_GXMaterialCB_UploadAndBind),          "GXMaterialCB_UploadAndBind",           "01_AdhocAndGxPool", true},
    {0x0292f510ULL,  310u, reinterpret_cast<void*>(&GameEngine_Material_BindShaderProgram),          "Material_BindShaderProgram",           "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 16 — ModelDraw Filter/Dispatch & Bucket Emitter, 2 funcs, 9,480 B)
    {0x0224df10ULL, 4611u, reinterpret_cast<void*>(&GameEngine_ModelDraw_FilterAndDispatch),         "ModelDraw_FilterAndDispatch",          "01_AdhocAndGxPool", true},
    {0x0224f120ULL, 4869u, reinterpret_cast<void*>(&GameEngine_ModelDraw_EmitBuckets),               "ModelDraw_EmitBuckets",                "01_AdhocAndGxPool", true},
    // Module 01: AdhocDraw & GXWorker Pool (Stage 1 Batch 17 — LightEnv Table Lookup & SFX Particle Mesh Draw, 2 funcs, 3,375 B)
    {0x022193d0ULL,  360u, reinterpret_cast<void*>(&GameEngine_LightEnvTable_FindOrInsert),          "LightEnvTable_FindOrInsert",           "01_AdhocAndGxPool", true},
    {0x028ec760ULL, 3015u, reinterpret_cast<void*>(&GameEngine_SfxParticleMesh_Draw),                "SfxParticleMesh_Draw",                 "01_AdhocAndGxPool", true},
    // Module 05: MoveMapStep & EMEVD (Stage 5 Batch 8 — Emevd_Step, EmevdEvent_Tick, 3 Hot Conds & Region/Dist Helpers, 7 funcs, 4,917 B)
    {0x012f0f90ULL, 2459u, reinterpret_cast<void*>(&GameEngine_Emevd_Step),                          "Emevd_Step",                           "05_MoveMapAndWorldChr", true},
    {0x01450690ULL,  752u, reinterpret_cast<void*>(&GameEngine_EmevdCond_DamageOrAct_Eval),          "EmevdCond_DamageOrAct_Eval",           "05_MoveMapAndWorldChr", true},
    {0x013189a0ULL,  288u, reinterpret_cast<void*>(&GameEngine_EmevdHelper_IsEntityInRegion),        "EmevdHelper_IsEntityInRegion",         "05_MoveMapAndWorldChr", true},
    {0x017b6fe0ULL,  264u, reinterpret_cast<void*>(&GameEngine_EmevdCond_InsideRegion_Eval),         "EmevdCond_InsideRegion_Eval",          "05_MoveMapAndWorldChr", true},
    {0x01314cc0ULL,  360u, reinterpret_cast<void*>(&GameEngine_EmevdHelper_CheckEntityDist),         "EmevdHelper_CheckEntityDist",          "05_MoveMapAndWorldChr", true},
    {0x017a70b0ULL,  264u, reinterpret_cast<void*>(&GameEngine_EmevdCond_EntityDist_Eval),           "EmevdCond_EntityDist_Eval",            "05_MoveMapAndWorldChr", true},
    {0x012ecdc0ULL,  530u, reinterpret_cast<void*>(&GameEngine_EmevdEvent_Tick),                     "EmevdEvent_Tick",                      "05_MoveMapAndWorldChr", true},
    // Module 05: WorldChrMan & EzWork (Stage 5 Batch 9 — WorldChrMan_StepActive, ChrIns_vtf8/vte0 & 4 EzWork Pushers, 7 funcs, 6,830 B)
    {0x019173b0ULL, 4900u, reinterpret_cast<void*>(&GameEngine_WorldChrMan_StepActive),              "WorldChrMan_StepActive",               "05_MoveMapAndWorldChr", true},
    {0x018bf460ULL,  763u, reinterpret_cast<void*>(&GameEngine_ChrIns_vtf8),                         "ChrIns_vtf8",                          "05_MoveMapAndWorldChr", true},
    {0x018be020ULL,  120u, reinterpret_cast<void*>(&GameEngine_ChrIns_vte0),                         "ChrIns_vte0",                          "05_MoveMapAndWorldChr", true},
    {0x01a64e80ULL,  261u, reinterpret_cast<void*>(&GameEngine_EzWork_PushChrWave1),                 "EzWork_PushChrWave1",                  "05_MoveMapAndWorldChr", true},
    {0x01a65020ULL,  261u, reinterpret_cast<void*>(&GameEngine_EzWork_PushChrWave3),                 "EzWork_PushChrWave3",                  "05_MoveMapAndWorldChr", true},
    {0x01a651c0ULL,  264u, reinterpret_cast<void*>(&GameEngine_EzWork_PushChrLod),                   "EzWork_PushChrLod",                    "05_MoveMapAndWorldChr", true},
    {0x01a652d0ULL,  261u, reinterpret_cast<void*>(&GameEngine_EzWork_PushChrDormant),               "EzWork_PushChrDormant",                "05_MoveMapAndWorldChr", true},
    {0x01e2bc10ULL, 2804u, reinterpret_cast<void*>(&GameEngine_WorldNvm_Update),                     "WorldNvm_Update",                      "05_MoveMapAndWorldChr", true},
    {0x01dcdad0ULL, 1364u, reinterpret_cast<void*>(&GameEngine_WorldNvm_UpdateAi),                   "WorldNvm_UpdateAi",                    "05_MoveMapAndWorldChr", true},
    {0x012e1e10ULL,  388u, reinterpret_cast<void*>(&GameEngine_WorldAreaAi_Update),                  "WorldAreaAi_Update",                   "05_MoveMapAndWorldChr", true},
    {0x012e4120ULL,  772u, reinterpret_cast<void*>(&GameEngine_WorldBlockAi_Update),                 "WorldBlockAi_Update",                  "05_MoveMapAndWorldChr", true},
    {0x01515cc0ULL,  384u, reinterpret_cast<void*>(&GameEngine_ChrRagdollCtrl_Update),               "ChrRagdollCtrl_Update",                "05_MoveMapAndWorldChr", true},
    {0x01515ec0ULL,  405u, reinterpret_cast<void*>(&GameEngine_ChrRagdollCtrl_StepPose),             "ChrRagdollCtrl_StepPose",              "05_MoveMapAndWorldChr", true},
    {0x0180f5e0ULL, 1477u, reinterpret_cast<void*>(&GameEngine_SprjRagdoll_BlendPose),               "SprjRagdoll_BlendPose",                "05_MoveMapAndWorldChr", true},
    {0x0180f450ULL,  385u, reinterpret_cast<void*>(&GameEngine_SprjRagdoll_DriveKeyframed),          "SprjRagdoll_DriveKeyframed",           "05_MoveMapAndWorldChr", true},
    {0x00b68a40ULL,  879u, reinterpret_cast<void*>(&GameEngine_HkPhysics_ApplyHardKeyFrame),         "HkPhysics_ApplyHardKeyFrame",          "05_MoveMapAndWorldChr", true},
};
constexpr std::size_t kEntryCount = sizeof(kEntriesStorage) / sizeof(kEntriesStorage[0]);
static_assert(kEntryCount <= kMaxEntries, "Live flag page holds up to 1,024 1-byte atomic flags");

std::mutex g_state_mutex;
volatile u8* g_live_flag_page = nullptr; // RW page adjacent to RX trampoline arena
bool g_entry_installed[kMaxEntries]{};
void* g_orig_trampolines[kMaxEntries]{};
std::atomic<GameEngineMode> g_mode{GameEngineMode::Off};
std::atomic<int> g_range_min{0};
std::atomic<int> g_range_max{0};
std::atomic<int> g_skip_min{-1};
std::atomic<int> g_skip_max{-1};
constexpr std::size_t kPinnedWords = 4u; // 256-bit lock-free skip-pin bitset
constexpr std::size_t kMaxPinnedBits = kPinnedWords * 64u;
std::array<std::atomic<std::uint64_t>, kPinnedWords> g_pinned_skips{};
std::atomic<std::uint32_t> g_disabled_mod_mask{0u};
std::atomic<std::size_t> g_installed_count{0};

bool IsPinnedBitSet(std::size_t idx) noexcept {
    if (idx >= kMaxPinnedBits) {
        return false;
    }
    const std::uint64_t word = g_pinned_skips[idx >> 6u].load(std::memory_order_relaxed);
    return ((word >> (idx & 63u)) & 1ULL) != 0ULL;
}

constexpr const char* kGeModuleNames[] = {
    "01_AdhocAndGxPool",
    "02_GraphicsAndLocation",
    "03_MenuAndMisc",
    "04_ClothAndHavokWorld",
    "05_MoveMapAndWorldChr",
};
constexpr std::size_t kGeModuleCount = sizeof(kGeModuleNames) / sizeof(kGeModuleNames[0]);

int FindGeModuleIndex(const char* mod_name) noexcept {
    if (!mod_name) return -1;
    for (std::size_t m = 0; m < kGeModuleCount; ++m) {
        if (std::strcmp(mod_name, kGeModuleNames[m]) == 0) {
            return static_cast<int>(m);
        }
    }
    return -1;
}
bool g_site2_expanded = false;
std::uint32_t g_auto_gx_extra = 0u;
bool g_boot_hk_pool_locked = false;
bool g_boot_sf_rw_locked = false;
bool g_boot_gx_16w_locked = false;

bool IsHavokPoolSyncVma(std::uint64_t vma) noexcept {
    switch (vma) {
    case 0x0423810ULL:
    case 0x0423880ULL:
    case 0x04238d0ULL:
    case 0x0423930ULL:
    case 0x04239a0ULL:
    case 0x0423a20ULL:
    case 0x04234b0ULL:
    case 0x0423610ULL:
    case 0x0423b70ULL:
        return true;
    default:
        return false;
    }
}

bool IsScaleformRwSyncVma(std::uint64_t vma) noexcept {
    switch (vma) {
    case 0x1f62e30ULL:
    case 0x1f59150ULL:
    case 0x1f58670ULL:
    case 0x1f62ae0ULL:
    case 0x1f62d10ULL:
        return true;
    default:
        return false;
    }
}

bool IsGx16wSyncVma(std::uint64_t vma) noexcept {
    return vma == 0x0e58310ULL || vma == 0x23824f0ULL;
}

const char* GetEngineEnv(const char* primary, const char* legacy) noexcept {
    if (const char* v = std::getenv(primary); v && v[0] != '\0') {
        return v;
    }
    if (legacy) {
        if (const char* v = std::getenv(legacy); v && v[0] != '\0') {
            return v;
        }
    }
    return nullptr;
}

GameEngineMode ParseEnvMode(const char* env_exp) noexcept {
    if (!env_exp || !env_exp[0]) {
        return GameEngineMode::NativeOpt; // Production default: Mode 2 (NativeOpt)
    }
    if (std::strcmp(env_exp, "0") == 0 || std::strcmp(env_exp, "off") == 0) {
        return GameEngineMode::Off;
    }
    if (std::strcmp(env_exp, "1") == 0 || std::strcmp(env_exp, "parity") == 0) {
        return GameEngineMode::Parity1to1;
    }
    if (std::strcmp(env_exp, "2") == 0 || std::strcmp(env_exp, "opt") == 0) {
        return GameEngineMode::NativeOpt;
    }
    return GameEngineMode::NativeOpt;
}

std::uint32_t ComputeAutoGxExtraWorkers() noexcept {
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw >= 28u) {
        return 6u; // 16-core / 32-thread+ dual-CCD CPUs (6+6 = 12 GXWorkers; 200/240 gate keeps light scenes on CCD-0)
    }
    if (hw >= 20u) {
        return 4u; // 12-core / 24-thread CPUs (6+4 = 10 GXWorkers)
    }
    if (hw >= 13u) {
        return 2u; // 8-core / 16-thread CPUs (6+2 = 8 GXWorkers)
    }
    return 0u; // <= 6-core / 12-thread CPUs stay on stock 6 GXWorkers
}

const char* ModeDisplayName(GameEngineMode m) noexcept {
    switch (m) {
    case GameEngineMode::Parity1to1:
        return "Mode 1 (C++20 1:1 Parity)";
    case GameEngineMode::NativeOpt:
        return "Mode 2 (C++20 NativeOpt)";
    case GameEngineMode::Off:
    default:
        return "OFF (Stock eboot.bin)";
    }
}

bool MatchesModuleFilter(const char* mod_name, const char* env_mods) noexcept {
    if (!env_mods || !env_mods[0] || std::strcmp(env_mods, "all") == 0) {
        return true;
    }
    const char* p = env_mods;
    while (*p) {
        while (*p == ',' || *p == ' ') ++p;
        const char* start = p;
        while (*p && *p != ',' && *p != ' ') ++p;
        const std::size_t len = static_cast<std::size_t>(p - start);
        if (len > 0 && std::strncmp(mod_name, start, len) == 0) {
            return true;
        }
    }
    return false;
}

void RefreshLiveFlagsLocked(const char* env_mods, bool is_boot = false) noexcept {
    const GameEngineMode mode = g_mode.load(std::memory_order_relaxed);
    g_ge_mode_fast.store(static_cast<int>(mode), std::memory_order_relaxed);
    if (!g_live_flag_page || kEntryCount == 0u) {
        return;
    }
    const bool master = (mode != GameEngineMode::Off);
    const int lo = g_range_min.load(std::memory_order_relaxed);
    const int hi = g_range_max.load(std::memory_order_relaxed);
    const int skip_lo = g_skip_min.load(std::memory_order_relaxed);
    const int skip_hi = g_skip_max.load(std::memory_order_relaxed);
    const std::uint32_t dis_mask = g_disabled_mod_mask.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kEntryCount; ++i) {
        const std::uint64_t vma = kEntriesStorage[i].vma;
        // Once worker threads are already running on Mode 2 sync primitives (Havok epoch pool,
        // Scaleform RW-lock, or 12-worker GX pool), keep their lifecycle hooks pinned active so
        // live bisection / switching GameEngine Mode -> OFF can never deadlock parked threads.
        const bool pinned_sync =
            !is_boot && g_entry_installed[i] &&
            ((g_boot_hk_pool_locked && IsHavokPoolSyncVma(vma)) ||
             (g_boot_sf_rw_locked && IsScaleformRwSyncVma(vma)) ||
             (g_boot_gx_16w_locked && IsGx16wSyncVma(vma)));
        const bool in_range = (static_cast<int>(i) >= lo && static_cast<int>(i) <= hi);
        const bool mod_ok =
            env_mods ? MatchesModuleFilter(kEntriesStorage[i].module_name, env_mods) : true;
        const bool skipped_rng =
            (skip_lo >= 0 && static_cast<int>(i) >= skip_lo && static_cast<int>(i) <= skip_hi);
        const bool skipped = skipped_rng || IsPinnedBitSet(i);
        const int mod_idx = FindGeModuleIndex(kEntriesStorage[i].module_name);
        const bool mod_dis =
            (mod_idx >= 0) && (((dis_mask >> static_cast<unsigned>(mod_idx)) & 1u) != 0u);
        const u8 val =
            (pinned_sync ||
             (master && g_entry_installed[i] && in_range && mod_ok && !skipped && !mod_dis))
                ? 1u
                : 0u;
        __atomic_store_n(&g_live_flag_page[i], val, __ATOMIC_RELEASE);
    }
    auto is_vma_active = [](std::uint64_t vma) noexcept -> bool {
        for (std::size_t i = 0; i < kEntryCount; ++i) {
            if (kEntriesStorage[i].vma == vma) {
                return __atomic_load_n(&g_live_flag_page[i], __ATOMIC_RELAXED) != 0u;
            }
        }
        return false;
    };

    // Bisection-safe guard: only enable lock-free Havok epoch sync when all 9
    // hkCpuJobThreadPool lifecycle/barrier hooks are simultaneously active (VMA lookup).
    const bool all_hk_pool_active =
        (g_boot_hk_pool_locked && !is_boot) ||
        ((mode == GameEngineMode::NativeOpt) &&
         is_vma_active(0x0423810ULL) && is_vma_active(0x0423880ULL) &&
         is_vma_active(0x04238d0ULL) && is_vma_active(0x0423930ULL) &&
         is_vma_active(0x04239a0ULL) && is_vma_active(0x0423a20ULL) &&
         is_vma_active(0x04234b0ULL) && is_vma_active(0x0423610ULL) &&
         is_vma_active(0x0423b70ULL));
    if (is_boot) {
        g_boot_hk_pool_locked = all_hk_pool_active;
    }
    SetHavokPoolFastSyncEligible(all_hk_pool_active);

    // Bisection-safe guard: only enable Mode 2 Scaleform RW-lock when all 5
    // `kVmaSfMutex` (`0x5594200`) runtime holders are active (VMA lookup).
    const bool all_sf_rw_active =
        (g_boot_sf_rw_locked && !is_boot) ||
        ((mode == GameEngineMode::NativeOpt) &&
         is_vma_active(0x1f62e30ULL) && is_vma_active(0x1f59150ULL) &&
         is_vma_active(0x1f58670ULL) && is_vma_active(0x1f62ae0ULL) &&
         is_vma_active(0x1f62d10ULL));
    if (is_boot) {
        g_boot_sf_rw_locked = all_sf_rw_active;
    }
    SetScaleformRwLockEligible(all_sf_rw_active);

    // Bisection-safe guard: only auto-enable extra GXWorkers (> 6) when Mode 2, all 6 cooperative
    // dantelion_gx worker-pool hooks, AND all 3 eboot 16w expansion sites (0x0e58310, 0x22d2d22, 0x23824f0) are active.
    const bool all_gx_16w_active =
        (g_boot_gx_16w_locked && !is_boot) ||
        ((mode == GameEngineMode::NativeOpt) && g_site2_expanded &&
         BbGoldenEngine::IsGxExtraWorkersReady() &&
         is_vma_active(0x0e58310ULL) && is_vma_active(0x23824f0ULL));
    if (is_boot) {
        g_boot_gx_16w_locked = all_gx_16w_active;
    }
    g_auto_gx_extra = all_gx_16w_active ? ComputeAutoGxExtraWorkers() : 0u;
    gx_adhoc_opt_set_auto_extra_workers(g_auto_gx_extra);
    gx_adhoc_opt_set_xray_recorder(Cmd294XRayEnabled() ? &GameEngine_RecordXRaySample : nullptr);
}

void EmitJmpAbs(u8*& dst, std::uintptr_t target) noexcept {
    dst[0] = 0xff;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    const std::uint64_t t64 = static_cast<std::uint64_t>(target);
    std::memcpy(dst + 6, &t64, 8);
    dst += 14;
}

void* MapNearGameEngineArena(std::uintptr_t code_base_addr, std::size_t total_bytes) noexcept {
    constexpr std::int64_t kJumpReach = 0x7000'0000LL;
    const std::size_t granule =
        std::max<std::size_t>(static_cast<std::size_t>(::sysconf(_SC_PAGESIZE)), 65536u);
    for (std::int64_t step = 1; step * (64LL << 20) < kJumpReach; ++step) {
        for (const std::int64_t sign : {-1LL, 1LL}) {
            const std::int64_t at =
                static_cast<std::int64_t>(code_base_addr) + sign * step * (64LL << 20);
            if (at <= 0) {
                continue;
            }
            auto* hint = reinterpret_cast<void*>(static_cast<std::uintptr_t>(at) & ~(granule - 1ULL));
            void* p = ::mmap(hint, total_bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED && p != nullptr) {
                return p;
            }
        }
    }
    return nullptr;
}

} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) noexcept {
    if (!image || size < 0x1200000ULL) {
        return;
    }
    g_ge_image_base = reinterpret_cast<std::uintptr_t>(image);
#if defined(_WIN32)
    g_ge_win32_tls_teb_offset =
        static_cast<std::uint32_t>(0x1480 + 8 * bb_guest_tls_slot());
#endif

    if (const char* env_xray = std::getenv("BB_MAIN_XRAY"); env_xray && env_xray[0] == '1') {
        g_ge_deep_xray.store(true, std::memory_order_relaxed);
    }

    if (kEntryCount == 0u) {
        const GameEngineMode mode = ParseEnvMode(GetEngineEnv("BB_GAME_ENGINE", "BB_CPU1_EXP"));
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_mode.store(mode, std::memory_order_release);
        g_ge_mode_fast.store(static_cast<int>(mode), std::memory_order_relaxed);
        std::printf("[GameEngine] Harness ready: 0 entries registered (state=%s)\n",
                    ModeDisplayName(mode));
        return;
    }

    const std::size_t page_sz = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::size_t granule = std::max<std::size_t>(page_sz, 65536u);
    const std::size_t flag_bytes = granule;
    const std::size_t code_bytes = 4u * granule; // 256 KiB RX trampoline & dispatch arena
    const std::size_t total_bytes = flag_bytes + code_bytes;

    void* arena = MapNearGameEngineArena(reinterpret_cast<std::uintptr_t>(image), total_bytes);
    if (!arena) {
        std::printf("[GameEngine] Failed to map near trampoline arena (%zu bytes)\n", total_bytes);
        return;
    }

    std::memset(arena, 0, flag_bytes);
    std::memset(static_cast<u8*>(arena) + flag_bytes, 0xcc, code_bytes);
    g_live_flag_page = static_cast<volatile u8*>(arena);
    u8* code_base = static_cast<u8*>(arena) + flag_bytes;
    u8* code_cur = code_base;
    u8* const code_end = code_base + code_bytes;

    ZydisDecoder decoder{};
    ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);

    std::size_t hooked = 0;
    for (std::size_t i = 0; i < kEntryCount; ++i) {
        const GameEngineEntry& e = kEntriesStorage[i];
        if (!e.detour_guest_entry) {
            g_entry_installed[i] = true;
            ++hooked;
            continue;
        }
        if (e.vma + 16u > size || code_cur + 192u > code_end) {
            continue;
        }

        u8* guest_fn = image + e.vma;
        u8* orig_tramp = code_cur;
        std::size_t stolen = 0;
        bool ok = true;
        bool ended_with_jmp = false;

        while (stolen < 5u) {
            ZydisDecodedInstruction insn{};
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, guest_fn + stolen,
                                                     32u - std::min<std::size_t>(stolen, 16u),
                                                     &insn, ops))) {
                ok = false;
                break;
            }
            const u8 op0 = guest_fn[stolen];
            if (insn.mnemonic == ZYDIS_MNEMONIC_JMP && insn.length == 5u && op0 == 0xe9) {
                std::int32_t rel32 = 0;
                std::memcpy(&rel32, guest_fn + stolen + 1u, 4);
                const std::uintptr_t target =
                    reinterpret_cast<std::uintptr_t>(guest_fn + stolen + 5u) +
                    static_cast<std::intptr_t>(rel32);
                EmitJmpAbs(code_cur, target);
                stolen += 5u;
                ended_with_jmp = true;
                break;
            }
            // Relocate Jcc rel8 (0x70..0x7f) and Jcc rel32 (0x0f 0x80..0x8f) in prologue
            // via inverted short branch over a 14-byte absolute jump (zero reg/flags clobber).
            if (insn.length == 2u && op0 >= 0x70u && op0 <= 0x7fu) {
                const auto rel8 = static_cast<std::int8_t>(guest_fn[stolen + 1u]);
                const std::uintptr_t target =
                    reinterpret_cast<std::uintptr_t>(guest_fn + stolen + 2u) +
                    static_cast<std::intptr_t>(rel8);
                code_cur[0] = static_cast<u8>(op0 ^ 0x01u);
                code_cur[1] = 14u;
                code_cur += 2;
                EmitJmpAbs(code_cur, target);
                stolen += 2u;
                continue;
            }
            if (insn.length == 6u && op0 == 0x0fu &&
                guest_fn[stolen + 1u] >= 0x80u && guest_fn[stolen + 1u] <= 0x8fu) {
                std::int32_t rel32 = 0;
                std::memcpy(&rel32, guest_fn + stolen + 2u, 4);
                const std::uintptr_t target =
                    reinterpret_cast<std::uintptr_t>(guest_fn + stolen + 6u) +
                    static_cast<std::intptr_t>(rel32);
                const u8 cc = static_cast<u8>(guest_fn[stolen + 1u] - 0x80u);
                code_cur[0] = static_cast<u8>(0x70u + (cc ^ 0x01u));
                code_cur[1] = 14u;
                code_cur += 2;
                EmitJmpAbs(code_cur, target);
                stolen += 6u;
                continue;
            }
            if ((insn.attributes & ZYDIS_ATTRIB_IS_RELATIVE) != 0) {
                ok = false;
                break;
            }
            std::memcpy(code_cur, guest_fn + stolen, insn.length);
            code_cur += insn.length;
            stolen += insn.length;
        }

        if (!ok || stolen < 5u) {
            code_cur = orig_tramp;
            std::printf("[GameEngine] Skipped 0x%07llx (%s): non-relocatable prologue\n",
                        static_cast<unsigned long long>(e.vma), e.name);
            continue;
        }
        if (!ended_with_jmp) {
            EmitJmpAbs(code_cur, reinterpret_cast<std::uintptr_t>(guest_fn + stolen));
        }

        code_cur = reinterpret_cast<u8*>((reinterpret_cast<std::uintptr_t>(code_cur) + 15ULL) &
                                         ~std::uintptr_t(15ULL));
        u8* dispatch_stub = code_cur;

        const std::int64_t flag_disp =
            reinterpret_cast<std::int64_t>(const_cast<u8*>(&g_live_flag_page[i])) -
            reinterpret_cast<std::int64_t>(code_cur + 7);
        if (flag_disp < -(1LL << 31) || flag_disp >= (1LL << 31)) {
            continue;
        }
        const auto flag_disp32 = static_cast<std::int32_t>(flag_disp);
        code_cur[0] = 0x80;
        code_cur[1] = 0x3d;
        std::memcpy(code_cur + 2, &flag_disp32, 4);
        code_cur[6] = 0x00;
        code_cur += 7;

        const std::int64_t je_rel =
            reinterpret_cast<std::int64_t>(orig_tramp) - reinterpret_cast<std::int64_t>(code_cur + 6);
        const auto je_rel32 = static_cast<std::int32_t>(je_rel);
        code_cur[0] = 0x0f;
        code_cur[1] = 0x84;
        std::memcpy(code_cur + 2, &je_rel32, 4);
        code_cur += 6;

        EmitJmpAbs(code_cur, reinterpret_cast<std::uintptr_t>(e.func_ptr));
        code_cur = reinterpret_cast<u8*>((reinterpret_cast<std::uintptr_t>(code_cur) + 15ULL) &
                                         ~std::uintptr_t(15ULL));

        const std::int64_t jmp_rel =
            reinterpret_cast<std::int64_t>(dispatch_stub) -
            reinterpret_cast<std::int64_t>(guest_fn + 5);
        if (jmp_rel < -(1LL << 31) || jmp_rel >= (1LL << 31)) {
            continue;
        }

        const std::uintptr_t p_begin =
            reinterpret_cast<std::uintptr_t>(guest_fn) & ~(page_sz - 1ULL);
        const std::uintptr_t p_end =
            (reinterpret_cast<std::uintptr_t>(guest_fn) + stolen + page_sz - 1ULL) &
            ~(page_sz - 1ULL);
        if (::mprotect(reinterpret_cast<void*>(p_begin), p_end - p_begin,
                       PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            continue;
        }
        const auto jmp_rel32 = static_cast<std::int32_t>(jmp_rel);
        guest_fn[0] = 0xe9;
        std::memcpy(guest_fn + 1, &jmp_rel32, 4);
        for (std::size_t pad = 5u; pad < stolen; ++pad) {
            guest_fn[pad] = 0x90;
        }
        ::mprotect(reinterpret_cast<void*>(p_begin), p_end - p_begin, Core::GuestCodeProtection());

        g_orig_trampolines[i] = orig_tramp;
        g_entry_installed[i] = true;
        ++hooked;
    }

    // Site 2 (`0x22d2d22` inside `0x22d2210`): expand inline `[scene6070 + 0x448]` 8-slot array
    // to 16 workers (`0..7` inline, `8..15` in RW arena tail initialized identically to `0xea75d0`).
    // Unlocks up to `6 + 6 = 12` GXWorkers safely alongside Site 1 (`0x0e58310`) & Site 3 (`0x23824f0`).
    bool site2_expanded = false;
    {
        constexpr std::uint64_t kSite2Off = 0x22d2d22ULL;
        static constexpr u8 kExpectedSite2[19] = {
            0x41, 0x8b, 0x8e, 0xa0, 0x20, 0x00, 0x00, // mov ecx, DWORD PTR [r14+0x20a0]
            0x48, 0x8d, 0x0c, 0x49,                   // lea rcx, [rcx+rcx*2]
            0x48, 0x8d, 0x84, 0xc8, 0x48, 0x04, 0x00, 0x00 // lea rax, [rax+rcx*8+0x448]
        };
        if (kSite2Off + sizeof(kExpectedSite2) <= size && code_cur + 96u <= code_end &&
            std::memcmp(image + kSite2Off, kExpectedSite2, sizeof(kExpectedSite2)) == 0) {
            // Place 8 x 24 B extra slots at offset 0x1000 of the RW flag page (well past 1,024 flags).
            u8* extra_slots = static_cast<u8*>(arena) + 0x1000u;
            const std::uint64_t slot_vtbl = ResolveVma(0x52e9440ULL); // 0x52e9430 + 0x10 (`0xea75d0`)
            for (std::size_t s = 0; s < 8u; ++s) {
                std::memcpy(extra_slots + s * 24u, &slot_vtbl, 8u);
                std::memset(extra_slots + s * 24u + 8u, 0, 16u);
            }

            code_cur = reinterpret_cast<u8*>((reinterpret_cast<std::uintptr_t>(code_cur) + 15ULL) &
                                             ~std::uintptr_t(15ULL));
            u8* s2_stub = code_cur;
            // mov ecx, DWORD PTR [r14+0x20a0]
            static constexpr u8 kLoadW[] = {0x41, 0x8b, 0x8e, 0xa0, 0x20, 0x00, 0x00};
            std::memcpy(code_cur, kLoadW, sizeof(kLoadW));
            code_cur += sizeof(kLoadW);
            // cmp ecx, 8; jae +17 (skip normal path)
            code_cur[0] = 0x83;
            code_cur[1] = 0xf9;
            code_cur[2] = 0x08;
            code_cur[3] = 0x73;
            code_cur[4] = 17u; // 4 + 8 + 5 = 17 bytes
            code_cur += 5;
            // Normal path (worker_id 0..7): lea rcx,[rcx+rcx*2]; lea rax,[rax+rcx*8+0x448]; jmp ret
            static constexpr u8 kNormPath[] = {
                0x48, 0x8d, 0x0c, 0x49,
                0x48, 0x8d, 0x84, 0xc8, 0x48, 0x04, 0x00, 0x00
            };
            std::memcpy(code_cur, kNormPath, sizeof(kNormPath));
            code_cur += sizeof(kNormPath);
            const std::uintptr_t s2_ret = reinterpret_cast<std::uintptr_t>(image + kSite2Off + 19u);
            const std::int64_t norm_rel =
                static_cast<std::int64_t>(s2_ret) -
                reinterpret_cast<std::int64_t>(code_cur + 5);
            const auto norm_rel32 = static_cast<std::int32_t>(norm_rel);
            code_cur[0] = 0xe9;
            std::memcpy(code_cur + 1, &norm_rel32, 4);
            code_cur += 5;
            // Extra path (worker_id 8..15): sub ecx,8; and ecx,7; lea rcx,[rcx+rcx*2];
            // lea rax,[rip+disp(extra_slots)]; lea rax,[rax+rcx*8]; jmp s2_ret
            static constexpr u8 kExtraPre[] = {
                0x83, 0xe9, 0x08,       // sub ecx, 8
                0x83, 0xe1, 0x07,       // and ecx, 7
                0x48, 0x8d, 0x0c, 0x49  // lea rcx, [rcx+rcx*2]
            };
            std::memcpy(code_cur, kExtraPre, sizeof(kExtraPre));
            code_cur += sizeof(kExtraPre);
            const std::int64_t slots_disp =
                reinterpret_cast<std::int64_t>(extra_slots) -
                reinterpret_cast<std::int64_t>(code_cur + 7);
            const auto slots_disp32 = static_cast<std::int32_t>(slots_disp);
            code_cur[0] = 0x48;
            code_cur[1] = 0x8d;
            code_cur[2] = 0x05;
            std::memcpy(code_cur + 3, &slots_disp32, 4);
            code_cur += 7;
            // lea rax, [rax+rcx*8]
            code_cur[0] = 0x48;
            code_cur[1] = 0x8d;
            code_cur[2] = 0x04;
            code_cur[3] = 0xc8;
            code_cur += 4;
            EmitJmpAbs(code_cur, s2_ret);

            u8* s2_guest = image + kSite2Off;
            const std::int64_t s2_jmp =
                reinterpret_cast<std::int64_t>(s2_stub) -
                reinterpret_cast<std::int64_t>(s2_guest + 5);
            if (s2_jmp >= -(1LL << 31) && s2_jmp < (1LL << 31)) {
                const std::uintptr_t p_begin =
                    reinterpret_cast<std::uintptr_t>(s2_guest) & ~(page_sz - 1ULL);
                const std::uintptr_t p_end =
                    (reinterpret_cast<std::uintptr_t>(s2_guest) + 19u + page_sz - 1ULL) &
                    ~(page_sz - 1ULL);
                if (::mprotect(reinterpret_cast<void*>(p_begin), p_end - p_begin,
                               PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
                    const auto s2_jmp32 = static_cast<std::int32_t>(s2_jmp);
                    s2_guest[0] = 0xe9;
                    std::memcpy(s2_guest + 1, &s2_jmp32, 4);
                    for (std::size_t pad = 5u; pad < 19u; ++pad) {
                        s2_guest[pad] = 0x90;
                    }
                    ::mprotect(reinterpret_cast<void*>(p_begin), p_end - p_begin,
                               Core::GuestCodeProtection());
                    site2_expanded = true;
                }
            }
        }
    }

    // Seal W^X: flag page stays RW, trampoline/dispatch arena becomes RX.
    ::mprotect(arena, flag_bytes, PROT_READ | PROT_WRITE);
    ::mprotect(code_base, code_bytes, PROT_READ | PROT_EXEC);
    g_installed_count.store(hooked, std::memory_order_release);
    g_site2_expanded = site2_expanded;

    const char* env_exp  = GetEngineEnv("BB_GAME_ENGINE", "BB_CPU1_EXP");
    const char* env_min  = GetEngineEnv("BB_GAME_ENGINE_MIN", "BB_CPU1_EXP_MIN");
    const char* env_max  = GetEngineEnv("BB_GAME_ENGINE_MAX", "BB_CPU1_EXP_MAX");
    const char* env_mods = GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES");

    const int last = static_cast<int>(kEntryCount) - 1;
    int min_idx = 0;
    int max_idx = last;
    if (env_min && *env_min) {
        min_idx = std::clamp(std::atoi(env_min), 0, last);
    }
    if (env_max && *env_max) {
        max_idx = std::clamp(std::atoi(env_max), min_idx, last);
    }
    g_range_min.store(min_idx, std::memory_order_relaxed);
    g_range_max.store(max_idx, std::memory_order_relaxed);

    const GameEngineMode mode = ParseEnvMode(env_exp);
    std::uint32_t auto_gx = 0u;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_mode.store(mode, std::memory_order_release);
        RefreshLiveFlagsLocked(env_mods, /*is_boot=*/true);
        auto_gx = g_auto_gx_extra;
    }
    std::printf("[GameEngine] Native CPU 1 Engine ready: %zu / %zu functions hooked "
                "(state=%s, range=[%d..%d], site2_16w=%s, auto_gx_extra=%u)\n",
                hooked, kEntryCount, ModeDisplayName(mode), min_idx, max_idx,
                site2_expanded ? "ON" : "OFF", auto_gx);
}

void SetMode(GameEngineMode mode) noexcept {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    g_mode.store(mode, std::memory_order_release);
    RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
}

GameEngineMode GetMode() noexcept {
    return g_mode.load(std::memory_order_acquire);
}

bool Enabled() noexcept {
    return g_mode.load(std::memory_order_relaxed) != GameEngineMode::Off;
}

bool IsParityMode() noexcept {
    return g_mode.load(std::memory_order_relaxed) == GameEngineMode::Parity1to1;
}

bool IsNativeOptMode() noexcept {
    return g_mode.load(std::memory_order_relaxed) == GameEngineMode::NativeOpt;
}

void SetActiveRange(int min_idx, int max_idx) noexcept {
    const int last = kEntryCount > 0u ? static_cast<int>(kEntryCount) - 1 : 0;
    const int lo = std::clamp(min_idx, 0, last);
    const int hi = std::clamp(max_idx, lo, last);
    std::lock_guard<std::mutex> lk(g_state_mutex);
    g_range_min.store(lo, std::memory_order_relaxed);
    g_range_max.store(hi, std::memory_order_relaxed);
    RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
}

void GetActiveRange(int& out_min_idx, int& out_max_idx) noexcept {
    out_min_idx = g_range_min.load(std::memory_order_relaxed);
    out_max_idx = g_range_max.load(std::memory_order_relaxed);
}

void SetLiveSkipRange(int skip_min_0based, int skip_max_0based) noexcept {
    const int last = kEntryCount > 0u ? static_cast<int>(kEntryCount) - 1 : 0;
    int lo = skip_min_0based;
    int hi = skip_max_0based;
    if (lo < 0 || hi < 0 || kEntryCount == 0u) {
        lo = -1;
        hi = -1;
    } else {
        lo = std::clamp(lo, 0, last);
        hi = std::clamp(hi, lo, last);
    }
    std::lock_guard<std::mutex> lk(g_state_mutex);
    g_skip_min.store(lo, std::memory_order_relaxed);
    g_skip_max.store(hi, std::memory_order_relaxed);
    RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
}

void GetLiveSkipRange(int& out_skip_min_0based, int& out_skip_max_0based) noexcept {
    out_skip_min_0based = g_skip_min.load(std::memory_order_relaxed);
    out_skip_max_0based = g_skip_max.load(std::memory_order_relaxed);
}

void TogglePinnedSkip(int idx_0based) noexcept {
    if (idx_0based < 0 || static_cast<std::size_t>(idx_0based) >= kEntryCount ||
        static_cast<std::size_t>(idx_0based) >= kMaxPinnedBits) {
        return;
    }
    const std::size_t idx = static_cast<std::size_t>(idx_0based);
    const std::uint64_t bit = 1ULL << (idx & 63u);
    std::lock_guard<std::mutex> lk(g_state_mutex);
    const std::uint64_t cur = g_pinned_skips[idx >> 6u].load(std::memory_order_relaxed);
    g_pinned_skips[idx >> 6u].store(cur ^ bit, std::memory_order_release);
    RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
}

void SetPinnedSkip(int idx_0based, bool pinned) noexcept {
    if (idx_0based < 0 || static_cast<std::size_t>(idx_0based) >= kEntryCount ||
        static_cast<std::size_t>(idx_0based) >= kMaxPinnedBits) {
        return;
    }
    const std::size_t idx = static_cast<std::size_t>(idx_0based);
    const std::uint64_t bit = 1ULL << (idx & 63u);
    std::lock_guard<std::mutex> lk(g_state_mutex);
    const std::uint64_t cur = g_pinned_skips[idx >> 6u].load(std::memory_order_relaxed);
    const std::uint64_t next = pinned ? (cur | bit) : (cur & ~bit);
    if (next != cur) {
        g_pinned_skips[idx >> 6u].store(next, std::memory_order_release);
        RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
    }
}

void PinSkipRange(int lo_0based, int hi_0based) noexcept {
    if (kEntryCount == 0u || lo_0based < 0 || hi_0based < lo_0based) {
        return;
    }
    const std::size_t limit = std::min(kEntryCount, kMaxPinnedBits);
    const std::size_t lo = std::min(static_cast<std::size_t>(lo_0based), limit - 1u);
    const std::size_t hi = std::min(static_cast<std::size_t>(hi_0based), limit - 1u);
    std::lock_guard<std::mutex> lk(g_state_mutex);
    bool changed = false;
    for (std::size_t idx = lo; idx <= hi; ++idx) {
        const std::uint64_t bit = 1ULL << (idx & 63u);
        const std::uint64_t cur = g_pinned_skips[idx >> 6u].load(std::memory_order_relaxed);
        const std::uint64_t next = cur | bit;
        if (next != cur) {
            g_pinned_skips[idx >> 6u].store(next, std::memory_order_release);
            changed = true;
        }
    }
    if (changed) {
        RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
    }
}

void ClearPinnedSkips() noexcept {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    bool changed = false;
    for (auto& w : g_pinned_skips) {
        if (w.exchange(0ULL, std::memory_order_release) != 0ULL) {
            changed = true;
        }
    }
    if (changed) {
        RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
    }
}

bool IsPinnedSkip(int idx_0based) noexcept {
    if (idx_0based < 0 || static_cast<std::size_t>(idx_0based) >= kEntryCount) {
        return false;
    }
    return IsPinnedBitSet(static_cast<std::size_t>(idx_0based));
}

std::size_t GetPinnedSkipCount() noexcept {
    std::size_t total = 0u;
    for (const auto& w : g_pinned_skips) {
        total += static_cast<std::size_t>(std::popcount(w.load(std::memory_order_relaxed)));
    }
    return total;
}

void SetLiveDisabledModuleMask(std::uint32_t mask) noexcept {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    g_disabled_mod_mask.store(mask, std::memory_order_relaxed);
    RefreshLiveFlagsLocked(GetEngineEnv("BB_GAME_ENGINE_MODULES", "BB_CPU1_EXP_MODULES"));
}

std::uint32_t GetLiveDisabledModuleMask() noexcept {
    return g_disabled_mod_mask.load(std::memory_order_relaxed);
}

std::size_t ModuleCount() noexcept {
    return kGeModuleCount;
}

const char* ModuleName(std::size_t mod_idx) noexcept {
    return (mod_idx < kGeModuleCount) ? kGeModuleNames[mod_idx] : "";
}

std::size_t EntryCount() noexcept {
    return kEntryCount;
}

std::size_t InstalledHookCount() noexcept {
    return g_installed_count.load(std::memory_order_acquire);
}

const GameEngineEntry* GetEntries() noexcept {
    return kEntryCount > 0u ? kEntriesStorage : nullptr;
}

int FindEntryIndexByVma(std::uint64_t vma) noexcept {
    for (std::size_t i = 0; i < kEntryCount; ++i) {
        if (kEntriesStorage[i].vma == vma) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool IsEntryActive(std::size_t idx) noexcept {
    if (!g_live_flag_page || idx >= kEntryCount) {
        return false;
    }
    return __atomic_load_n(&g_live_flag_page[idx], __ATOMIC_ACQUIRE) != 0u;
}

void* GetOriginalTrampoline(std::size_t idx) noexcept {
    if (idx >= kEntryCount) {
        return nullptr;
    }
    return g_orig_trampolines[idx];
}

void* GetOriginalTrampolineByVma(std::uint64_t vma) noexcept {
    for (std::size_t i = 0; i < kEntryCount; ++i) {
        if (kEntriesStorage[i].vma == vma) {
            return g_orig_trampolines[i];
        }
    }
    return nullptr;
}

} // namespace BbGameEngine

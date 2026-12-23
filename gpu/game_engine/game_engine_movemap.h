// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_movemap.h
//
// Module 05 (`05_MoveMapAndWorldChr`):
//   Stage 5 Batch 1 — 13 functions (3,646 B PS4 ASM):
//     Havok hkCpuJobThreadPool lock-free atomic epoch barrier (9 functions, 1,550 B):
//       0x0423810 (  98 B) HkCpuJobThreadPool_AddThread
//       0x0423880 (  68 B) HkCpuJobThreadPool_RemoveThread
//       0x04238d0 (  94 B) HkCpuJobThreadPool_ProcessWorkLoad
//       0x0423930 (  94 B) HkCpuJobThreadPool_ProcessAllJobs
//       0x04239a0 ( 110 B) HkCpuJobThreadPool_ProcessJobQueue
//       0x0423a20 (  88 B) HkCpuJobThreadPool_WaitForCompletion
//       0x04234b0 ( 261 B) HkCpuJobThreadPool_WorkerLoop
//       0x0423610 ( 491 B) HkCpuJobThreadPool_Dtor
//       0x0423b70 ( 246 B) HkCpuJobThreadPool_SetNumThreads
//     hkbWorld + LuaEvent core dispatchers (4 functions, 1,824 B + 272 B):
//       0x094c490 ( 518 B) HkbWorld_StepMultithreaded
//       0x094be20 ( 299 B) HkbWorld_PreCharUpdate
//       0x094d040 ( 744 B) HkbWorld_AddNextJobs
//       0x0154a680 ( 263 B) LuaEvent_Update
// ============================================================================
#pragma once

#include <cstdint>
#include <cstring>

#include "common/types.h"

namespace BbGameEngine {

/// 1/64-frame sampled telemetry for `hkCpuJobThreadPool` + `hkbWorld` + `LuaEvent`.
/// Zero static TLS (`+0 B PT_TLS`).
struct Stage5XRaySnapshot {
    // hkCpuJobThreadPool wave & barrier counters (across all Havok callers per frame)
    std::uint64_t pool_waves = 0;
    std::uint64_t pool_fast_waves = 0;
    std::uint64_t pool_samples = 0;
    std::uint64_t pool_dispatch_ns = 0;
    std::uint64_t pool_wait_ns = 0;
    std::uint64_t pool_worker_futex_wakes = 0;
    std::uint64_t pool_main_futex_waits = 0;
    std::uint32_t pool_workers = 0;

    // hkbWorld::stepMultithreaded (0x094c490) 1/64-sampled breakdown
    std::uint64_t hkb_samples = 0;
    std::uint64_t hkb_pre_ns = 0;       // 0x094c6a0
    std::uint64_t hkb_char_ns = 0;      // 0x094be20 loop
    std::uint64_t hkb_add_ns = 0;       // 0x094d040 (wave 0..2 job push)
    std::uint64_t hkb_post_ns = 0;      // 0x094d040 (final case 3 post-step)
    std::uint64_t hkb_wave_disp_ns = 0; // vtbl[0x28] processAllJobs
    std::uint64_t hkb_wave_main_ns = 0; // 0x0420880 main thread job processing
    std::uint64_t hkb_wave_wait_ns = 0; // vtbl[0x40] waitForCompletion
    std::uint64_t hkb_waves_tot = 0;
    // hkbWorld Post (case 3 of 0x094d040) sub-phase breakdown
    std::uint64_t hkb_post_ae30_ns = 0;
    std::uint64_t hkb_post_cc20_ns = 0;
    std::uint64_t hkb_post_b380_ns = 0;
    std::uint64_t hkb_post_cdb0_ns = 0;
    std::uint64_t hkb_post_lst_ns = 0;
    // 0x009923e0 (inside 0x0094ae30) plugin probe + per-SceneModifier breakdown
    std::uint64_t hkb_p992_cnt = 0;
    std::uint64_t hkb_p992_ns = 0;
    std::uint64_t hkb_p992_hot_vt = 0;
    std::uint64_t hkb_sm_rag_ns = 0;
    std::uint64_t hkb_sm_cc_l1_ns = 0;
    std::uint64_t hkb_sm_cc_ph_ns = 0;
    std::uint64_t hkb_sm_cc_l2_ns = 0;
    std::uint64_t hkb_sm_foot_ns = 0;
    std::uint64_t hkb_sm_hand_ns = 0;
    std::uint64_t hkb_sm_dock_ns = 0;
    std::uint64_t hkb_sm_cc_cnt = 0;
    std::uint64_t hkb_sm_foot_cnt = 0;
    std::uint64_t hkb_sm_cc_vt = 0;
    std::uint64_t hkb_sm_phys_vt = 0;

    // DLBinaryEvent (0x0207e780 / 0x0207e8f0) adaptive-spin telemetry
    static constexpr std::size_t kMaxDlEvCallers = 4u;
    struct DlEvCallerBucket {
        std::uint64_t caller_vma = 0;
        std::uint64_t waits = 0;
        std::uint64_t ns = 0;
    };
    std::uint64_t dlev_main_waits = 0;
    std::uint64_t dlev_main_fast = 0;
    std::uint64_t dlev_main_spin = 0;
    std::uint64_t dlev_main_cond = 0;
    std::uint64_t dlev_main_ns = 0;
    std::uint64_t dlev_wrk_spin = 0;
    std::uint64_t dlev_wrk_cond = 0;
    DlEvCallerBucket dlev_callers[kMaxDlEvCallers]{};

    // DLTaskWorkerPool (0x02032200 / 0x02032370) Mode 2 cooperative main-thread drain
    std::uint64_t dlpool_sync_flushes = 0;
    std::uint64_t dlpool_q_sum = 0;
    std::uint64_t dlpool_main_helped = 0;
    std::uint64_t dlpool_wakes_sent = 0;

    // LuaEvent (0x0154a680 -> 0x01312ff0) 1/64-sampled breakdown
    std::uint64_t lua_samples = 0;
    std::uint64_t lua_1312_ns = 0;      // 0x01312ff0
    std::uint64_t lua_1339_ns = 0;      // 0x01339b50 inside 0x01312ff0
    std::uint64_t lua_12f0_ns = 0;      // 0x012f0f90 inside 0x01312ff0
    std::uint64_t lua_1322_ns = 0;      // 0x01322970 inside 0x01312ff0
    std::uint64_t lua_13c6_ns = 0;      // 0x013c6360
    std::uint64_t lua_free_ns = 0;      // deferred list free loop
    std::uint64_t lua_13d3_ns = 0;      // 0x013d3030
    std::uint64_t emevd_events = 0;     // 0x012ec380 calls per sampled frame
    std::uint64_t emevd_groups = 0;     // cond groups evaluated per sampled frame
    std::uint64_t emevd_hot_vt = 0;     // top cond-group vtable
    std::uint64_t emevd_conds = 0;      // individual conditions evaluated per sampled frame
    static constexpr std::size_t kMaxEmevdCondVts = 8u;
    struct EmevdCondVtBucket {
        std::uint64_t vt_vma = 0;
        std::uint64_t count = 0;
    };
    std::uint64_t emevd_cond_hot_vt = 0; // hottest individual condition vtable
    std::uint64_t eflag_hits = 0;       // EventFlagMan_GetFlag L1 block-cache hits
    std::uint64_t eflag_total = 0;      // EventFlagMan_GetFlag total lookups on main thread
    EmevdCondVtBucket emevd_cond_vts[kMaxEmevdCondVts]{};

    // WorldChrMan_StepActive (`0x019173b0`) + ChrIns_vtf8 (`0x018bf460`) 1/64-sampled breakdown
    std::uint64_t wcm_samples = 0;
    std::uint64_t wcm_n_act = 0;
    std::uint64_t wcm_n_lod = 0;
    std::uint64_t wcm_n_dorm = 0;
    std::uint64_t wcm_build_ns = 0;
    std::uint64_t wcm_sort_ns = 0;
    std::uint64_t wcm_wait0_ns = 0;
    std::uint64_t wcm_w1_pre_ns = 0;
    std::uint64_t wcm_w1_kick_ns = 0;
    std::uint64_t wcm_w1_wake_ns = 0;
    std::uint64_t wcm_w1_p0_ns = 0;
    std::uint64_t wcm_w1_rest_ns = 0;
    std::uint64_t wcm_w1_mcnt = 0;
    std::uint64_t wcm_w1_wait_ns = 0;
    std::uint64_t wcm_w1_post_ns = 0;
    std::uint64_t wcm_p2_ns = 0;
    std::uint64_t wcm_hkb_ns = 0;
    std::uint64_t wcm_wait2_ns = 0;
    std::uint64_t wcm_w3_pre_ns = 0;
    std::uint64_t wcm_w3_kick_ns = 0;
    std::uint64_t wcm_w3_wake_ns = 0;
    std::uint64_t wcm_w3_p0_ns = 0;
    std::uint64_t wcm_w3_rest_ns = 0;
    std::uint64_t wcm_w3_mcnt = 0;
    std::uint64_t wcm_w3_wait_ns = 0;
    std::uint64_t wcm_tail_kick_ns = 0;
    std::uint64_t wcm_vtf8_ns = 0;
    std::uint64_t wcm_vtf8_1a4d_ns = 0;
    std::uint64_t wcm_vtf8_1515_ns = 0;
    std::uint64_t wcm_vtf8_speff_ns = 0;
    std::uint64_t wcm_vtf8_tail_ns = 0;
    std::uint64_t wcm_vt110_ns = 0;

    // WorldNvm_Update (`0x01e2bc10`) & WorldNvm_UpdateAi (`0x01dcdad0`) 1/64-sampled breakdown
    std::uint64_t nvm_samples = 0;
    std::uint64_t nvm_blk_ns = 0;      // 0x1e24090 block loop
    std::uint64_t nvm_ai_ns = 0;       // 0x1dcdad0 SprjHkAiManager
    std::uint64_t nvm_ai_mt = 0;       // [rbx+0xf0] multithreaded flag count
    std::uint64_t nvm_ai_sec = 0;      // r15d navmesh sections
    std::uint64_t nvm_ai_dirty = 0;    // dirty AI characters pushed to stepCharacters
    std::uint64_t nvm_ai_rr_ns = 0;    // AABB + bitfield + round-robin + list walk
    std::uint64_t nvm_ai_sil_ns = 0;   // 0x8c8360/0x8c8350 stepSilhouettes
    std::uint64_t nvm_ai_path_ns = 0;  // 0x895bd0/0x897390 stepPathSearches
    std::uint64_t nvm_ai_chr_ns = 0;   // 0x8a07a0/0x8a0790 stepCharacters
    std::uint64_t nvm_frust_ns = 0;    // 0x1d16830 frustum
    std::uint64_t nvm_s34b0_ns = 0;    // 0x12334b0
    std::uint64_t nvm_s8ad0_ns = 0;    // 0x1238ad0 dynamic navmesh
    std::uint64_t nvm_dbgloop_ns = 0;  // 0x1e211b0 triple-nested loop
    std::uint64_t nvm_dbg_tot = 0;     // nav chunks scanned
    std::uint64_t nvm_dbg_called = 0;  // nav chunks actually calling 0x1e211b0
    std::uint64_t nvm_tail_ns = 0;     // 0x1dd34b0 + 0x123bb50

    // SprjWorldAreaAi (`0x012e1e10`) & SprjWorldBlockAi (`0x012e4120`) 1/61-sampled breakdown
    std::uint64_t wai_samples = 0;     // sampled WorldAreaAi calls (prime stride 61 hits all 14 blocks)
    std::uint64_t wai_sub_cnt = 0;     // WorldBlockAi calls inside sampled WorldAreaAi calls
    std::uint64_t wai_act_cnt = 0;     // WorldBlockAi calls passing [[r14+0x8]+0x90] != 0
    std::uint64_t wai_d41d0_ns = 0;    // 0x12d41d0 x4 perception/list updates
    std::uint64_t wai_b9230_ns = 0;    // 0x12b9230 group updates
    std::uint64_t wai_b9230_cnt = 0;   // 0x12b9230 call count
    std::uint64_t wai_tmr_ns = 0;      // [r14+0xc0] timer array update/compact
    std::uint64_t wai_vt10_ns = 0;     // [r14+0xc8]->vt10 update

    // ChrRagdollCtrl (`0x01515cc0`/`0x01515ec0`/`0x0180f5e0`/`0x0180f450`) breakdown (synced to wcm_samples)
    std::uint64_t rag_d3c5_ns = 0;     // 0x1d3c500 lazy bone-pose build
    std::uint64_t rag_d3c5_cnt = 0;
    std::uint64_t rag_df90_ns = 0;     // 0x180df90 active ragdoll path
    std::uint64_t rag_df90_cnt = 0;
    std::uint64_t rag_11040_ns = 0;    // 0x1811040 LOD ragdoll path
    std::uint64_t rag_11040_cnt = 0;
    std::uint64_t rag_11650_ns = 0;    // 0x1811650 inactive/culled ragdoll path
    std::uint64_t rag_11650_cnt = 0;
    std::uint64_t rag_f5e0_ns = 0;     // 0x180f5e0 BlendPose
    std::uint64_t rag_f5e0_cnt = 0;
    std::uint64_t rag_f5e0_blend = 0;  // calls taking 0 < w < 1 blend path
    std::uint64_t rag_f450_ns = 0;     // 0x180f450 DriveKeyframed total
    std::uint64_t rag_f450_cnt = 0;
    std::uint64_t rag_f450_map_ns = 0; // 0x6b3e40 skeleton mapper
    std::uint64_t rag_f450_syn_ns = 0; // 0x6c4f00 pose model-space sync
    std::uint64_t rag_f450_lp_ns = 0;  // per-bone keyframe loop + 0xb68240 (1 NowNs/char)
    std::uint64_t rag_f450_skip = 0;   // bones skipped via (body.flags & 2) == 0
    std::uint64_t rag_f450_act = 0;    // bones driven via ApplyHardKeyFrame
};

/// Atomically reads & resets the Stage 5 X-Ray accumulators since the last snapshot.
Stage5XRaySnapshot ConsumeStage5XRaySnapshot() noexcept;

/// True when all 9 `hkCpuJobThreadPool` detours are active (bisection-safe guard so
/// partial `BB_CPU1_EXP_MIN/MAX` ranges never mix fast-epoch and guest-semaphore sides).
void SetHavokPoolFastSyncEligible(bool eligible) noexcept;

/// Exact 1:1 Dinkumware `std::map` Red-Black tree lookup + MSB bit test for
/// `SprjEventFlagMan::GetFlag` (`0x01399bf0`).
///
/// Uses exact Barrett multiply-shift for `divisor == 1000` (`0 <= uflag < 2^31`)
/// and NEVER caches `block_id -> block_base` pointers across calls: Bloodborne
/// dynamically remaps `m29` Chalice Altar blocks (`0x013b89b0` `SelectChaliceAltar`:
/// `12900..12909`, `72900..72909`, `92900..92909`) and `kind == 2` dynamic map
/// blocks (`0x013bb590`, `0x013bc3a0`, `0x013b6540`) via `std::map::erase(key)`
/// + `std::map::insert(key, new_entry)`, which leaves `(sentinel, root, map_size,
/// flat_base, divisor)` unchanged and would serve stale altar/map flag pointers
/// from any pointer cache.
inline std::uint8_t EventFlagManLookupFlag(const std::uint8_t* mgr, std::int32_t flag_id) noexcept {
    if (!mgr || flag_id < 0) {
        return 0u;
    }

    auto load_u32 = [](const std::uint8_t* p) noexcept -> std::uint32_t {
        std::uint32_t v = 0u;
        std::memcpy(&v, p, sizeof(v));
        return v;
    };
    auto load_ptr = [](const std::uint8_t* p) noexcept -> const std::uint8_t* {
        const std::uint8_t* v = nullptr;
        std::memcpy(&v, p, sizeof(v));
        return v;
    };

    const std::uint32_t uflag   = static_cast<std::uint32_t>(flag_id);
    const std::uint32_t divisor = load_u32(mgr + 0x1c);
    if (divisor == 0u) {
        return 0u;
    }

    std::uint32_t block_id = 0u;
    std::uint32_t rem = 0u;
    if (divisor == 1000u) {
        // Exact for all 0 <= uflag < 2^31: floor(uflag / 1000).
        block_id = static_cast<std::uint32_t>((static_cast<std::uint64_t>(uflag) * 0x10624dd3ULL) >> 38);
        rem = uflag - block_id * 1000u;
    } else {
        block_id = uflag / divisor;
        rem = uflag - block_id * divisor;
    }

    const auto* sentinel = load_ptr(mgr + 0x38);
    if (!sentinel) {
        return 0u;
    }
    const auto* lb  = sentinel;
    const auto* cur = load_ptr(sentinel + 0x08);
    while (cur[0x19] == 0u) {
        if (load_u32(cur + 0x20) < block_id) {
            cur = load_ptr(cur + 0x10);
        } else {
            lb  = cur;
            cur = load_ptr(cur + 0x00);
        }
    }
    if (lb == sentinel || load_u32(lb + 0x20) > block_id) {
        return 0u;
    }

    const std::uint8_t* block_base = nullptr;
    const std::uint32_t kind = load_u32(lb + 0x28);
    if (kind == 2u) {
        block_base = load_ptr(lb + 0x30);
    } else if (kind == 1u) {
        const std::uint32_t stride = load_u32(mgr + 0x20);
        const auto* flat_base      = load_ptr(mgr + 0x28);
        const std::uint32_t bidx   = load_u32(lb + 0x30);
        block_base = flat_base + static_cast<std::uint64_t>(stride * bidx);
    } else {
        return 0u;
    }
    if (!block_base) {
        return 0u;
    }

    const std::uint8_t byte_val = block_base[rem >> 3];
    const std::uint32_t bit_idx = (~rem) & 7u;
    return static_cast<std::uint8_t>((byte_val >> bit_idx) & 1u);
}

extern "C" {

void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_AddThread(void* pool) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_RemoveThread(void* pool) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_ProcessWorkLoad(void* pool, void* fn, void* arg) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_ProcessAllJobs(void* pool, void* queue, int job_type) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_ProcessJobQueue(void* pool, void* queue, int job_type) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_WaitForCompletion(void* pool) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_WorkerLoop(void* pool, int worker_idx, void* thread_mem) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_Dtor(void* pool) noexcept;
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_SetNumThreads(void* pool, int target_threads) noexcept;

void PS4_SYSV_ABI GameEngine_HkbWorld_StepMultithreaded(void* world, void* job_queue, void* thread_pool,
                                        float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbWorld_PreCharUpdate(void* char_info, void* character, void* world,
                                    float dt) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_HkbWorld_AddNextJobs(void* world, void* job_queue) noexcept;
void PS4_SYSV_ABI GameEngine_HkbWorld_PostPlugins(void* world, void* char_infos, void* poses,
                                  std::int32_t count, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbWorld_StepPluginList(void* char_map, void** items, std::int32_t count,
                                     float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbSceneMod_Ragdoll(void* mod, void* char_map, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbSceneMod_CharCtrl(void* mod, void* char_map, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbSceneMod_FootIk(void* mod, void* char_map, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbSceneMod_HandIk(void* mod, void* char_map, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbSceneMod_HandIkFixup(void* mod, void* char_map, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkbSceneMod_Docking(void* mod, void* char_map, float dt) noexcept;
std::int32_t PS4_SYSV_ABI GameEngine_DLBinaryEvent_Set(void* ev, std::uint8_t value) noexcept;
std::int32_t PS4_SYSV_ABI GameEngine_DLBinaryEvent_Wait(void* ev, std::uint32_t timeout_ms) noexcept;
void PS4_SYSV_ABI GameEngine_DLTaskWorkerPool_FlushAndWake(void* pool) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(void* pool) noexcept;
void PS4_SYSV_ABI GameEngine_LuaEvent_Update(float dt) noexcept;
void PS4_SYSV_ABI GameEngine_LuaEvent_Sub1312ff0(void* obj, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdEvent_UpdateThunk(void* ev, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdEvent_EvalCondGroups(void* cond_mgr, void* step_arg, void* ev) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCondGroup_Eval(void* grp, void* step_arg, void* ev) noexcept;
void* PS4_SYSV_ABI GameEngine_HkHardwareInfo_Create() noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_EventFlag_Eval(void* cond, void* step_arg, void* ev) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_EventFlagMan_GetFlag(void* self_unused, std::int32_t flag_id) noexcept;
std::int32_t PS4_SYSV_ABI GameEngine_EmevdEvent_EvalCondGroupById(void* grp_list_hdr, std::int8_t group_id) noexcept;
void* PS4_SYSV_ABI GameEngine_WorldChrMan_FindEntityById(std::int32_t entity_id, std::int32_t unused_esi,
                                                         std::int32_t* out_err) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_CondGroup_Eval(void* cond, void* step_arg, void* ev) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_EntityState_Eval(void* cond, void* step_arg, void* ev) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_ChrAction_Eval(void* cond, void* step_arg, void* ev) noexcept;
void PS4_SYSV_ABI GameEngine_Emevd_Step(void* mgr, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdEvent_Tick(void* ev, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_DamageOrAct_Eval(void* cond, void* step_arg, void* ev) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_InsideRegion_Eval(void* cond, void* step_arg, void* ev) noexcept;
void PS4_SYSV_ABI GameEngine_EmevdCond_EntityDist_Eval(void* cond, void* step_arg, void* ev) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_EmevdHelper_IsEntityInRegion(void* mgr, std::int32_t entity_id,
                                                                  std::int32_t region_id) noexcept;
std::uint8_t PS4_SYSV_ABI GameEngine_EmevdHelper_CheckEntityDist(void* unused_rdi, std::int32_t ent_a,
                                                                 std::int32_t ent_b,
                                                                 float max_dist) noexcept;
void PS4_SYSV_ABI GameEngine_WorldChrMan_StepActive(void* wcm, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_ChrIns_vtf8(void* chr) noexcept;
void PS4_SYSV_ABI GameEngine_ChrIns_vte0(void* chr) noexcept;
void PS4_SYSV_ABI GameEngine_EzWork_PushChrWave1(void* ez_work, void* chr) noexcept;
void PS4_SYSV_ABI GameEngine_EzWork_PushChrWave3(void* ez_work, void* chr) noexcept;
void PS4_SYSV_ABI GameEngine_EzWork_PushChrLod(void* ez_work, void* chr) noexcept;
void PS4_SYSV_ABI GameEngine_EzWork_PushChrDormant(void* ez_work, void* chr) noexcept;
void PS4_SYSV_ABI GameEngine_WorldNvm_Update(void* nvm, void* cam, std::uint8_t do_blocks,
                                             std::uint8_t do_ai) noexcept;
void PS4_SYSV_ABI GameEngine_WorldNvm_UpdateAi(void* ai_mgr, void* step_arg) noexcept;
void PS4_SYSV_ABI GameEngine_WorldAreaAi_Update(void* area_ai, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_WorldBlockAi_Update(void* block_ai, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_ChrRagdollCtrl_Update(void* rag_ctrl, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_ChrRagdollCtrl_StepPose(void* rag_ctrl, void* mat3x4, float dt) noexcept;
void PS4_SYSV_ABI GameEngine_SprjRagdoll_BlendPose(void* ragdoll, void* world_from_model,
                                                   void* bone_pose, float weight) noexcept;
void PS4_SYSV_ABI GameEngine_SprjRagdoll_DriveKeyframed(void* ragdoll, void* world_from_model,
                                                        void* bone_pose, float inv_dt) noexcept;
void PS4_SYSV_ABI GameEngine_HkPhysics_ApplyHardKeyFrame(void* hkp_world, std::uint32_t body_id,
                                                         const void* target_pos,
                                                         const void* target_quat,
                                                         float dt) noexcept;
std::int32_t PS4_SYSV_ABI GameEngine_DLAdaptiveMutex_Lock(void* mtx) noexcept;
std::uint64_t* PS4_SYSV_ABI GameEngine_EzCopy_ParallelCopy(std::uint64_t* group, std::uint64_t unused1,
                                                           std::uint64_t pool, void* dst,
                                                           const void* src, std::size_t n) noexcept;
void PS4_SYSV_ABI GameEngine_GX_FlushWait(void* ctx) noexcept;
std::uint64_t PS4_SYSV_ABI GameEngine_MoviePlayer_Draw(void* player, void* ctx, void* out_view) noexcept;
std::uint64_t PS4_SYSV_ABI GameEngine_MoviePlayer_Close(void* player) noexcept;
std::uint32_t PS4_SYSV_ABI GameEngine_RenderQueue_Partition(void* q_ptr, std::uint32_t first,
                                                            std::uint32_t last,
                                                            std::uint32_t max_chunks) noexcept;
std::uint32_t PS4_SYSV_ABI GameEngine_RenderQueue_ParallelFor(void* q_ptr, void* ctx_ptr,
                                                              std::uint32_t first,
                                                              std::uint32_t last,
                                                              std::uint32_t limit) noexcept;
std::uint64_t PS4_SYSV_ABI GameEngine_Water_Update(void* manager) noexcept;
std::uint64_t PS4_SYSV_ABI GameEngine_Water_Task(void* self, void* context, void* param) noexcept;

} // extern "C"

} // namespace BbGameEngine

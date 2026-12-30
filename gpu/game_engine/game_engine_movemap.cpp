// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_movemap.cpp
//
// Module 05 (`05_MoveMapAndWorldChr`) — Stage 5 Batch 1 (13 functions, 3,646 B):
//   - Lock-free atomic epoch barrier for Havok `hkCpuJobThreadPool` (used by
//     `hkbWorld::stepMultithreaded` 3x/f, `HavokWorldUpdate` 1-2x/f, and
//     `HavokClothUpdate` 1x/f), eliminating ~24+ kernel mutex/semaphore wakes
//     and `MOMainThread` futex `ThreadSync` sleeps per frame in Mode 2.
//   - Exact 1:1 C++20 decompilation of `hkbWorld::stepMultithreaded` (`0x94c490`),
//     `hkbWorld::preCharUpdate` (`0x94be20`), `hkbWorld::addNextJobs` (`0x94d040`),
//     and `LuaEvent` (`0x154a680`) with zero-overhead 1/64-frame X-Ray telemetry.
// ============================================================================

#include "bbport_frame_rate.h"
#include "game_engine/game_engine_movemap.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <mutex>
#include <thread>
#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

#include "bbcoop_api.h"
#include "common/atomic_wait.h"
#include "game_engine/game_engine_registry.h"
#include "game_engine/game_engine_runtime.h"
#include "shim/bbport_cheats.h"

extern "C" void runtime_memory_note_write(std::uintptr_t address, std::uint64_t size);

namespace BbGameEngine {

namespace {

// Guest `eboot.bin` unslid VMAs (verified via objdump on original PS4 eboot.bin)
constexpr std::uintptr_t kVmaTlsMonitorGot      = 0x053e4100ULL;
constexpr std::uintptr_t kVmaTlsHkThreadMemGot  = 0x053e40f8ULL;
constexpr std::uintptr_t kVmaHkBaseAlloc        = 0x054018b0ULL;
constexpr std::uintptr_t kVmaHkPoolVtbl         = 0x051bef80ULL; // 0x051bef70 + 0x10
constexpr std::uintptr_t kVmaHkWorkerEntry      = 0x004233b0ULL;
constexpr std::uintptr_t kVmaHkProcAllJobsThunk = 0x00423990ULL;
constexpr std::uintptr_t kVmaHkProcQueueThunk   = 0x00423a10ULL;

// hkMonitorStream tag strings (for exact Mode 1 1:1 parity)
constexpr std::uintptr_t kVmaStrHkbStepBegin    = 0x047c874dULL;
constexpr std::uintptr_t kVmaStrHkbStepTag      = 0x047c876bULL;
constexpr std::uintptr_t kVmaStrHkbStepWave0    = 0x047c8773ULL;
constexpr std::uintptr_t kVmaStrHkbStepWave1    = 0x047c877cULL;
constexpr std::uintptr_t kVmaStrHkbStepWave2    = 0x047c8785ULL;
constexpr std::uintptr_t kVmaStrHkbStepEnd      = 0x047c878eULL;
constexpr std::uintptr_t kVmaStrHkbCharBegin    = 0x047c8791ULL;
constexpr std::uintptr_t kVmaStrHkbPostBegin    = 0x047c8741ULL;
constexpr std::uintptr_t kVmaStrHkbEnd          = 0x047c8735ULL;

// hkbSceneModifier monitor strings & vtables (`0x00991dd0`..`0x00992330`)
constexpr std::uintptr_t kVmaStrSmRagdoll       = 0x047da2fcULL;
constexpr std::uintptr_t kVmaStrSmCharCtrl      = 0x047da31eULL;
constexpr std::uintptr_t kVmaStrSmFootIk        = 0x047da34cULL;
constexpr std::uintptr_t kVmaStrSmHandIk        = 0x047da36dULL;
constexpr std::uintptr_t kVmaStrSmHandIkFixup   = 0x047da38eULL;
constexpr std::uintptr_t kVmaStrSmDocking       = 0x047da3b4ULL;
constexpr std::uintptr_t kVmaStrSmEnd           = 0x047da3d6ULL;
constexpr std::uintptr_t kVmaVtblSmRagdoll      = 0x0528e1a0ULL;
constexpr std::uintptr_t kVmaVtblSmCharCtrl     = 0x0528e1e0ULL;
constexpr std::uintptr_t kVmaVtblSmFootIk       = 0x0528e220ULL;
constexpr std::uintptr_t kVmaVtblSmHandIk       = 0x0528e260ULL;
constexpr std::uintptr_t kVmaVtblSmHandIkFixup  = 0x0528e2a0ULL;
constexpr std::uintptr_t kVmaVtblSmDocking      = 0x0528e2e0ULL;

// DLBinaryEvent error strings (`0x0207e780` / `0x0207e8f0`)
constexpr std::uintptr_t kVmaStrDlEvFile        = 0x0493bc26ULL;
constexpr std::uintptr_t kVmaStrDlEvInitMsg     = 0x0493bc92ULL;
constexpr std::uintptr_t kVmaStrDlMtxFile       = 0x0493c20eULL;
constexpr std::uintptr_t kVmaStrDlMtxAgain      = 0x0493c2bdULL;
constexpr std::uintptr_t kVmaStrDlMtxInval      = 0x0493c2f3ULL;
constexpr std::uintptr_t kVmaStrDlMtxDeadlk     = 0x0493c319ULL;
constexpr std::uintptr_t kVmaStrDlMtxUnk        = 0x0493c34dULL;
constexpr std::uintptr_t kVmaStrDlCondFile      = 0x0493c0afULL;
constexpr std::uintptr_t kVmaStrDlCondInval     = 0x0493c275ULL;

inline bool LowCoreCountCpu() noexcept {
    static const bool low_cores = [] {
        const unsigned hw = std::thread::hardware_concurrency();
        return hw > 0u && hw <= 8u;
    }();
    return low_cores;
}

inline std::uint64_t DlEvMainSpinNs() noexcept {
    return LowCoreCountCpu() ? 10000ULL : 150000ULL;
}
inline std::uint64_t DlEvWorkerSpinNs() noexcept {
    return LowCoreCountCpu() ? 0ULL : 25000ULL;
}

// DLTaskWorkerPool (`0x02032200` / `0x02032370`) globals, vtables & error strings
constexpr std::uintptr_t kVmaDlPoolCachedAlloc  = 0x05540668ULL;
constexpr std::uintptr_t kVmaDlPoolWakeCbVtbl   = 0x053b2f60ULL;
constexpr std::uintptr_t kVmaDlPoolWakeTaskVtbl = 0x053b3290ULL;
constexpr std::uintptr_t kVmaStrDlRefUnrefErr   = 0x04940331ULL;
constexpr std::uintptr_t kVmaStrEzWorkFile      = 0x0493afb6ULL;
constexpr std::uintptr_t kVmaStrEzWorkUnknown   = 0x0493aff1ULL;

// LuaEvent globals & strings (`0x0154a680`, `0x01312ff0`)
constexpr std::uintptr_t kVmaLuaGlobal1         = 0x0553b0c8ULL;
constexpr std::uintptr_t kVmaLuaGlobal2         = 0x0553b108ULL;
constexpr std::uintptr_t kVmaLuaGlobal3         = 0x0553b0c0ULL;
constexpr std::uintptr_t kVmaLuaGlobal4         = 0x05556678ULL;
constexpr std::uintptr_t kVmaLuaStepArgVtbl     = 0x052efd40ULL; // 0x052efd30 + 0x10
constexpr std::uintptr_t kVmaLuaParamFinderVtbl = 0x05320b40ULL;
constexpr std::uintptr_t kVmaStrLuaErrFile      = 0x0493b369ULL;
constexpr std::uintptr_t kVmaStrLuaErrExpr      = 0x0493b3bdULL;
constexpr std::uintptr_t kVmaStrLuaErrFunc      = 0x0493b1abULL;
constexpr std::uintptr_t kVmaStrLuaErrFunc2     = 0x0493117dULL;

// `hkCpuJobThreadPool` exact guest layout (0x358 bytes, 12 embedded worker slots):
//   +0x000: vtbl
//   +0x008: hkReferencedObject header
//   +0x010 + i * 0x40 (i = 0..11): WorkerThreadData (0x40 B each)
//     +0x00: hkCpuJobThreadPool* m_pool
//     +0x08: hkThread m_thread (0x10 B)
//     +0x18: int32 m_threadId (i + 1)
//     +0x1c: int32 m_hardwareThreadId
//     +0x20: uint8 m_killThread
//     +0x21: uint8 m_clearTimers
//     +0x28: hkSemaphore m_semaphore (8 B)
//     +0x30: void* m_timerBegin
//     +0x38: void* m_timerEnd
//   +0x310: void (*m_workLoadFn)(void*)
//   +0x318: void* m_workLoadArg
//   +0x320: struct { void* queue; int32 jobType; } m_jobQueueArgs
//   +0x330: hkSemaphore m_completionSemaphore (8 B)
//   +0x338: int32 m_numThreads (0..11)
//   +0x33c: int32 m_timerBufferSize
//   +0x340: uint8 m_gcThreadMemoryOnNextCompletion
//   +0x341: uint8 m_isRunning
//   +0x348: const char* m_threadName
//   +0x350: uint32 m_stackSize
constexpr std::size_t kMaxHkWorkers = 12u;

using VoidPtrFn      = void (PS4_SYSV_ABI*)(void*);
using SemaAcquireFn  = void (PS4_SYSV_ABI*)(void*);
using SemaReleaseFn  = void (PS4_SYSV_ABI*)(void*, int);
using SemaDtorFn     = void (PS4_SYSV_ABI*)(void*);
using ThreadStartFn  = int (PS4_SYSV_ABI*)(void*, void*, void*, const char*, std::uint32_t);
using ThreadJoinFn   = void (PS4_SYSV_ABI*)(void*);
using ThreadDtorFn   = void (PS4_SYSV_ABI*)(void*);
using WorkLoadFn     = void (PS4_SYSV_ABI*)(void*);
using MemSysGetFn    = void* (PS4_SYSV_ABI*)();
using MemSysGcFn     = void (PS4_SYSV_ABI*)(void*, void*);

[[gnu::always_inline]] inline void HkMonitorPush16(std::uintptr_t str_vma) noexcept {
    auto** slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsMonitorGot);
    std::uint8_t* mon = *slot;
    std::uint8_t* cur = *reinterpret_cast<std::uint8_t**>(mon + 0x08);
    if (cur < *reinterpret_cast<std::uint8_t**>(mon + 0x18)) {
        *reinterpret_cast<std::uintptr_t*>(cur) = ResolveVma(str_vma);
        *reinterpret_cast<std::uint32_t*>(cur + 0x08) = static_cast<std::uint32_t>(__rdtsc());
        *reinterpret_cast<std::uint8_t**>(mon + 0x08) = cur + 0x10;
    }
}

[[gnu::always_inline]] inline void HkMonitorPush24(std::uintptr_t str1_vma,
                                                   std::uintptr_t str2_vma) noexcept {
    auto** slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsMonitorGot);
    std::uint8_t* mon = *slot;
    std::uint8_t* cur = *reinterpret_cast<std::uint8_t**>(mon + 0x08);
    if (cur < *reinterpret_cast<std::uint8_t**>(mon + 0x18)) {
        *reinterpret_cast<std::uintptr_t*>(cur) = ResolveVma(str1_vma);
        *reinterpret_cast<std::uintptr_t*>(cur + 0x10) = ResolveVma(str2_vma);
        *reinterpret_cast<std::uint32_t*>(cur + 0x08) = static_cast<std::uint32_t>(__rdtsc());
        *reinterpret_cast<std::uint8_t**>(mon + 0x08) = cur + 0x18;
    }
}

// ============================================================================
// Stage 5 X-Ray Telemetry Accumulators (zero static TLS)
// ============================================================================
struct Stage5XRayState {
    std::atomic<std::uint64_t> pool_waves{0};
    std::atomic<std::uint64_t> pool_fast_waves{0};
    std::atomic<std::uint64_t> pool_samples{0};
    std::atomic<std::uint64_t> pool_dispatch_ns{0};
    std::atomic<std::uint64_t> pool_wait_ns{0};
    std::atomic<std::uint64_t> pool_worker_futex_wakes{0};
    std::atomic<std::uint64_t> pool_main_futex_waits{0};
    std::atomic<std::uint32_t> pool_workers{0};

    std::atomic<std::uint64_t> hkb_calls{0};
    std::atomic<std::uint64_t> hkb_samples{0};
    std::atomic<std::uint64_t> hkb_pre_ns{0};
    std::atomic<std::uint64_t> hkb_char_ns{0};
    std::atomic<std::uint64_t> hkb_add_ns{0};
    std::atomic<std::uint64_t> hkb_post_ns{0};
    std::atomic<std::uint64_t> hkb_wave_disp_ns{0};
    std::atomic<std::uint64_t> hkb_wave_main_ns{0};
    std::atomic<std::uint64_t> hkb_wave_wait_ns{0};
    std::atomic<std::uint64_t> hkb_waves_tot{0};
    std::atomic<std::uint64_t> hkb_post_ae30_ns{0};
    std::atomic<std::uint64_t> hkb_post_cc20_ns{0};
    std::atomic<std::uint64_t> hkb_post_b380_ns{0};
    std::atomic<std::uint64_t> hkb_post_cdb0_ns{0};
    std::atomic<std::uint64_t> hkb_post_lst_ns{0};
    std::atomic<std::uint64_t> hkb_p992_cnt{0};
    std::atomic<std::uint64_t> hkb_p992_ns{0};
    std::atomic<std::uint64_t> hkb_p992_hot_vt{0};
    std::atomic<std::uint64_t> hkb_sm_rag_ns{0};
    std::atomic<std::uint64_t> hkb_sm_cc_l1_ns{0};
    std::atomic<std::uint64_t> hkb_sm_cc_ph_ns{0};
    std::atomic<std::uint64_t> hkb_sm_cc_l2_ns{0};
    std::atomic<std::uint64_t> hkb_sm_foot_ns{0};
    std::atomic<std::uint64_t> hkb_sm_hand_ns{0};
    std::atomic<std::uint64_t> hkb_sm_dock_ns{0};
    std::atomic<std::uint64_t> hkb_sm_cc_cnt{0};
    std::atomic<std::uint64_t> hkb_sm_foot_cnt{0};
    std::atomic<std::uint64_t> hkb_sm_cc_vt{0};
    std::atomic<std::uint64_t> hkb_sm_phys_vt{0};
    bool hkb_sample_active = false;

    std::atomic<std::uint64_t> dlev_main_waits{0};
    std::atomic<std::uint64_t> dlev_main_fast{0};
    std::atomic<std::uint64_t> dlev_main_spin{0};
    std::atomic<std::uint64_t> dlev_main_cond{0};
    std::atomic<std::uint64_t> dlev_main_ns{0};
    std::atomic<std::uint64_t> dlev_wrk_spin{0};
    std::atomic<std::uint64_t> dlev_wrk_cond{0};
    struct AtomicDlEvCaller {
        std::atomic<std::uint64_t> caller_vma{0};
        std::atomic<std::uint64_t> waits{0};
        std::atomic<std::uint64_t> ns{0};
    };
    AtomicDlEvCaller dlev_callers[Stage5XRaySnapshot::kMaxDlEvCallers]{};

    std::atomic<std::uint64_t> dlpool_sync_flushes{0};
    std::atomic<std::uint64_t> dlpool_q_sum{0};
    std::atomic<std::uint64_t> dlpool_main_helped{0};
    std::atomic<std::uint64_t> dlpool_wakes_sent{0};

    std::atomic<std::uint64_t> lua_calls{0};
    std::atomic<std::uint64_t> lua_samples{0};
    std::atomic<std::uint64_t> lua_1312_ns{0};
    std::atomic<std::uint64_t> lua_1339_ns{0};
    std::atomic<std::uint64_t> lua_12f0_ns{0};
    std::atomic<std::uint64_t> lua_1322_ns{0};
    std::atomic<std::uint64_t> lua_13c6_ns{0};
    std::atomic<std::uint64_t> lua_free_ns{0};
    std::atomic<std::uint64_t> lua_13d3_ns{0};
    std::atomic<std::uint64_t> emevd_events{0};
    std::atomic<std::uint64_t> emevd_groups{0};
    std::atomic<std::uint64_t> emevd_hot_vt{0};
    std::atomic<std::uint64_t> emevd_conds{0};
    struct AtomicEmevdCondVt {
        std::atomic<std::uint64_t> vt_vma{0};
        std::atomic<std::uint64_t> count{0};
    };
    AtomicEmevdCondVt emevd_cond_vts[Stage5XRaySnapshot::kMaxEmevdCondVts]{};
    std::atomic<std::uint64_t> emevd_cond_hot_vt{0};
    std::atomic<std::uint64_t> eflag_hits{0};
    std::atomic<std::uint64_t> eflag_total{0};
    bool lua_sample_active = false;

    std::atomic<std::uint64_t> wcm_calls{0};
    std::atomic<std::uint64_t> wcm_samples{0};
    std::atomic<std::uint64_t> wcm_n_act{0};
    std::atomic<std::uint64_t> wcm_n_lod{0};
    std::atomic<std::uint64_t> wcm_n_dorm{0};
    std::atomic<std::uint64_t> wcm_build_ns{0};
    std::atomic<std::uint64_t> wcm_sort_ns{0};
    std::atomic<std::uint64_t> wcm_wait0_ns{0};
    std::atomic<std::uint64_t> wcm_w1_pre_ns{0};
    std::atomic<std::uint64_t> wcm_w1_kick_ns{0};
    std::atomic<std::uint64_t> wcm_w1_wake_ns{0};
    std::atomic<std::uint64_t> wcm_w1_p0_ns{0};
    std::atomic<std::uint64_t> wcm_w1_rest_ns{0};
    std::atomic<std::uint64_t> wcm_w1_mcnt{0};
    std::atomic<std::uint64_t> wcm_w1_wait_ns{0};
    std::atomic<std::uint64_t> wcm_w1_post_ns{0};
    std::atomic<std::uint64_t> wcm_p2_ns{0};
    std::atomic<std::uint64_t> wcm_hkb_ns{0};
    std::atomic<std::uint64_t> wcm_wait2_ns{0};
    std::atomic<std::uint64_t> wcm_w3_pre_ns{0};
    std::atomic<std::uint64_t> wcm_w3_kick_ns{0};
    std::atomic<std::uint64_t> wcm_w3_wake_ns{0};
    std::atomic<std::uint64_t> wcm_w3_p0_ns{0};
    std::atomic<std::uint64_t> wcm_w3_rest_ns{0};
    std::atomic<std::uint64_t> wcm_w3_mcnt{0};
    std::atomic<std::uint64_t> wcm_w3_wait_ns{0};
    std::atomic<std::uint64_t> wcm_tail_kick_ns{0};
    std::atomic<std::uint64_t> wcm_vtf8_ns{0};
    std::atomic<std::uint64_t> wcm_vtf8_1a4d_ns{0};
    std::atomic<std::uint64_t> wcm_vtf8_1515_ns{0};
    std::atomic<std::uint64_t> wcm_vtf8_speff_ns{0};
    std::atomic<std::uint64_t> wcm_vtf8_tail_ns{0};
    std::atomic<std::uint64_t> wcm_vt110_ns{0};
    bool wcm_sample_active = false;

    std::atomic<std::uint64_t> nvm_calls{0};
    std::atomic<std::uint64_t> nvm_samples{0};
    std::atomic<std::uint64_t> nvm_blk_ns{0};
    std::atomic<std::uint64_t> nvm_ai_ns{0};
    std::atomic<std::uint64_t> nvm_ai_mt{0};
    std::atomic<std::uint64_t> nvm_ai_sec{0};
    std::atomic<std::uint64_t> nvm_ai_dirty{0};
    std::atomic<std::uint64_t> nvm_ai_rr_ns{0};
    std::atomic<std::uint64_t> nvm_ai_sil_ns{0};
    std::atomic<std::uint64_t> nvm_ai_path_ns{0};
    std::atomic<std::uint64_t> nvm_ai_chr_ns{0};
    std::atomic<std::uint64_t> nvm_frust_ns{0};
    std::atomic<std::uint64_t> nvm_s34b0_ns{0};
    std::atomic<std::uint64_t> nvm_s8ad0_ns{0};
    std::atomic<std::uint64_t> nvm_dbgloop_ns{0};
    std::atomic<std::uint64_t> nvm_dbg_tot{0};
    std::atomic<std::uint64_t> nvm_dbg_called{0};
    std::atomic<std::uint64_t> nvm_tail_ns{0};
    bool nvm_sample_active = false;

    std::atomic<std::uint64_t> wai_calls{0};
    std::atomic<std::uint64_t> wai_samples{0};
    std::atomic<std::uint64_t> wai_sub_cnt{0};
    std::atomic<std::uint64_t> wai_act_cnt{0};
    std::atomic<std::uint64_t> wai_d41d0_ns{0};
    std::atomic<std::uint64_t> wai_b9230_ns{0};
    std::atomic<std::uint64_t> wai_b9230_cnt{0};
    std::atomic<std::uint64_t> wai_tmr_ns{0};
    std::atomic<std::uint64_t> wai_vt10_ns{0};
    bool wai_sample_active = false;

    std::atomic<std::uint64_t> rag_d3c5_ns{0};
    std::atomic<std::uint64_t> rag_d3c5_cnt{0};
    std::atomic<std::uint64_t> rag_df90_ns{0};
    std::atomic<std::uint64_t> rag_df90_cnt{0};
    std::atomic<std::uint64_t> rag_11040_ns{0};
    std::atomic<std::uint64_t> rag_11040_cnt{0};
    std::atomic<std::uint64_t> rag_11650_ns{0};
    std::atomic<std::uint64_t> rag_11650_cnt{0};
    std::atomic<std::uint64_t> rag_f5e0_ns{0};
    std::atomic<std::uint64_t> rag_f5e0_cnt{0};
    std::atomic<std::uint64_t> rag_f5e0_blend{0};
    std::atomic<std::uint64_t> rag_f450_ns{0};
    std::atomic<std::uint64_t> rag_f450_cnt{0};
    std::atomic<std::uint64_t> rag_f450_map_ns{0};
    std::atomic<std::uint64_t> rag_f450_syn_ns{0};
    std::atomic<std::uint64_t> rag_f450_lp_ns{0};
    std::atomic<std::uint64_t> rag_f450_skip{0};
    std::atomic<std::uint64_t> rag_f450_act{0};
};

Stage5XRayState g_s5_xray;
std::atomic<bool> g_hk_pool_fast_eligible{false};
std::atomic<std::uint64_t> g_main_thread_id_bits{0ULL};
// Non-owning pointer to the active `hkCpuJobThreadPool` while inside `hkbWorld::stepMultithreaded`
// on `MOMainThread`, enabling zero-overhead parallel execution of read-only `hkbSceneModifier`
// loops (e.g. `hkbFootIkSceneModifier::modify`) on our already-hot `FastPoolSync` workers.
std::uint8_t* g_active_hkb_pool = nullptr;

inline void RecordEmevdCondVt(std::uint64_t vt_vma) noexcept {
    if (vt_vma == 0ULL) {
        return;
    }
    for (std::size_t i = 0; i < Stage5XRaySnapshot::kMaxEmevdCondVts; ++i) {
        auto& b = g_s5_xray.emevd_cond_vts[i];
        std::uint64_t cur = b.vt_vma.load(std::memory_order_relaxed);
        if (cur == vt_vma) {
            b.count.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }
        if (cur == 0ULL &&
            b.vt_vma.compare_exchange_strong(cur, vt_vma, std::memory_order_relaxed)) {
            b.count.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }
    }
}

inline void RecordDlEvMainCaller(std::uint64_t caller_vma, std::uint64_t dt_ns) noexcept {
    if (caller_vma == 0ULL) {
        return;
    }
    for (std::size_t i = 0; i < Stage5XRaySnapshot::kMaxDlEvCallers; ++i) {
        auto& b = g_s5_xray.dlev_callers[i];
        std::uint64_t cur = b.caller_vma.load(std::memory_order_relaxed);
        if (cur == caller_vma) {
            b.waits.fetch_add(1ULL, std::memory_order_relaxed);
            b.ns.fetch_add(dt_ns, std::memory_order_relaxed);
            return;
        }
        if (cur == 0ULL &&
            b.caller_vma.compare_exchange_strong(cur, caller_vma, std::memory_order_relaxed)) {
            b.waits.fetch_add(1ULL, std::memory_order_relaxed);
            b.ns.fetch_add(dt_ns, std::memory_order_relaxed);
            return;
        }
    }
}

[[gnu::always_inline]] inline std::uint64_t CurrentThreadIdBits() noexcept {
    const std::thread::id tid = std::this_thread::get_id();
    std::uint64_t bits = 0ULL;
    static_assert(sizeof(tid) <= sizeof(bits), "std::thread::id must fit in uint64_t");
    std::memcpy(&bits, &tid, sizeof(tid));
    return bits;
}

[[gnu::always_inline]] inline void DlEvLockMutex(void* mtx) noexcept {
    using LogErr3Fn = void (PS4_SYSV_ABI*)(const void*, int, const void*);
    const int err = ResolveFn<int (PS4_SYSV_ABI*)(void*)>(0x02bbfef8ULL)(mtx);
    if (err == 0 || static_cast<std::uint32_t>(err) == 0x8002003cu) {
        return;
    }
    auto fn_log = ResolveFn<LogErr3Fn>(0x020b55b0ULL);
    const std::uint32_t uerr = static_cast<std::uint32_t>(err);
    if (uerr == 0x8002000bu) {
        fn_log(GuestPtr<void>(kVmaStrDlMtxFile), 0x80, GuestPtr<void>(kVmaStrDlMtxAgain));
    } else if (uerr == 0x80020016u) {
        fn_log(GuestPtr<void>(kVmaStrDlMtxFile), 0x82, GuestPtr<void>(kVmaStrDlMtxInval));
    } else if (uerr == 0x80020023u) {
        fn_log(GuestPtr<void>(kVmaStrDlMtxFile), 0x84, GuestPtr<void>(kVmaStrDlMtxDeadlk));
    } else {
        fn_log(GuestPtr<void>(kVmaStrDlMtxFile), 0x86, GuestPtr<void>(kVmaStrDlMtxUnk));
    }
}

[[gnu::always_inline]] inline void DlEvUnlockMutex(void* mtx) noexcept {
    using LogErr3Fn = void (PS4_SYSV_ABI*)(const void*, int, const void*);
    const int err = ResolveFn<int (PS4_SYSV_ABI*)(void*)>(0x02bbff08ULL)(mtx);
    if (err == 0 || static_cast<std::uint32_t>(err) == 0x80020001u) {
        return;
    }
    auto fn_log = ResolveFn<LogErr3Fn>(0x020b55b0ULL);
    if (static_cast<std::uint32_t>(err) == 0x80020016u) {
        fn_log(GuestPtr<void>(kVmaStrDlMtxFile), 0xc0, GuestPtr<void>(kVmaStrDlMtxInval));
    } else {
        fn_log(GuestPtr<void>(kVmaStrDlMtxFile), 0xc5, GuestPtr<void>(kVmaStrDlMtxUnk));
    }
}

// ============================================================================
// Lock-Free Atomic Epoch Barrier for `hkCpuJobThreadPool`
//
// Each `hkCpuJobThreadPool*` created by the game (only 1-2 total in Bloodborne)
// binds to one cache-line-isolated `FastPoolSync` slot. Mode (`use_fast`) is
// latched ONCE per pool lifetime on first touch so workers and main thread
// NEVER disagree even under live mode toggling or partial index bisection.
//
// Synchronization correctness (Dekker seq_cst store-load ordering):
//   - Wake path:
//       Main:   dispatch_gen++ (rel); wake_seq++ (seq_cst);
//               if (sleeping_workers.load(seq_cst) > 0) wake_seq.notify_all();
//       Worker: spin 120 us; then sleeping_workers++ (seq_cst);
//               if (wake_seq.load(seq_cst) == last_wake && !kill) wake_seq.wait(last_wake);
//               sleeping_workers-- (rel);
//   - Completion path:
//       Worker: if (remaining.fetch_sub(1, seq_cst) == 1)
//                   if (main_sleeping.load(seq_cst) > 0) remaining.notify_all();
//       Main:   spin 500 us; then main_sleeping++ (seq_cst);
//               while ((r = remaining.load(seq_cst)) != 0) remaining.wait(r);
//               main_sleeping-- (rel);
// ============================================================================
struct alignas(64) FastPoolSync {
    std::atomic<void*> pool_ptr{nullptr};
    bool use_fast = false;
    bool wave_sample_active = false;

    alignas(64) std::atomic<std::uint64_t> dispatch_gen{0};
    std::atomic<std::uint32_t> dispatch_n{0};
    alignas(64) std::atomic<std::uint32_t> wake_seq{0};
    std::atomic<std::int32_t> sleeping_workers{0};

    alignas(64) std::atomic<std::int32_t> remaining{0};
    std::atomic<std::int32_t> main_sleeping{0};

    alignas(64) std::atomic<std::uint64_t> worker_start_gen[kMaxHkWorkers]{};

    void ResetForBind(bool fast) noexcept {
        use_fast = fast;
        wave_sample_active = false;
        dispatch_gen.store(0ULL, std::memory_order_relaxed);
        dispatch_n.store(0u, std::memory_order_relaxed);
        wake_seq.store(0u, std::memory_order_relaxed);
        sleeping_workers.store(0, std::memory_order_relaxed);
        remaining.store(0, std::memory_order_relaxed);
        main_sleeping.store(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < kMaxHkWorkers; ++i) {
            worker_start_gen[i].store(0ULL, std::memory_order_relaxed);
        }
    }
};

constexpr std::size_t kMaxPools = 16u;
FastPoolSync g_pool_syncs[kMaxPools]{};
std::mutex g_pool_bind_mtx;

// Scale Havok pool spin budgets by core count: on >8-thread CPUs (e.g. 16c/32t dual-CCD),
// 25 us worker spin + 500 us main spin eliminates steady-state ThreadSync futexes; on <=8-thread
// CPUs (6c/6t i5-8400, 4c/8t Steam Deck), workers park immediately (0 us) and main caps at 10 us
// so spinning threads never starve the very worker or GPU pipeline thread they share cores with.
inline std::uint64_t PoolWorkerSpinNs() noexcept {
    return LowCoreCountCpu() ? 0ULL : 25000ULL;
}
inline std::uint64_t PoolMainWaitSpinNs() noexcept {
    return LowCoreCountCpu() ? 10000ULL : 500000ULL;
}

[[gnu::always_inline]] inline FastPoolSync* FindPoolSyncFast(void* pool) noexcept {
    for (std::size_t i = 0; i < kMaxPools; ++i) {
        if (g_pool_syncs[i].pool_ptr.load(std::memory_order_acquire) == pool) {
            return &g_pool_syncs[i];
        }
    }
    return nullptr;
}

FastPoolSync* GetOrCreatePoolSync(void* pool) noexcept {
    if (auto* s = FindPoolSyncFast(pool)) {
        return s;
    }
    std::scoped_lock lock(g_pool_bind_mtx);
    for (std::size_t i = 0; i < kMaxPools; ++i) {
        if (g_pool_syncs[i].pool_ptr.load(std::memory_order_relaxed) == pool) {
            return &g_pool_syncs[i];
        }
    }
    const bool fast =
        NativeOptActive() && g_hk_pool_fast_eligible.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < kMaxPools; ++i) {
        if (g_pool_syncs[i].pool_ptr.load(std::memory_order_relaxed) == nullptr) {
            g_pool_syncs[i].ResetForBind(fast);
            g_pool_syncs[i].pool_ptr.store(pool, std::memory_order_release);
            return &g_pool_syncs[i];
        }
    }
    return nullptr;
}

void ReleasePoolSync(void* pool) noexcept {
    std::scoped_lock lock(g_pool_bind_mtx);
    for (std::size_t i = 0; i < kMaxPools; ++i) {
        if (g_pool_syncs[i].pool_ptr.load(std::memory_order_relaxed) == pool) {
            g_pool_syncs[i].pool_ptr.store(nullptr, std::memory_order_release);
            return;
        }
    }
}

[[gnu::always_inline]] inline std::uint8_t* WorkerSlotPtr(std::uint8_t* pool,
                                                          int idx) noexcept {
    return pool + 0x10 + static_cast<std::size_t>(idx) * 0x40u;
}

inline void DispatchWorkers(std::uint8_t* pool, void* fn, void* arg) noexcept {
    pool[0x341] = 1u; // m_isRunning = true
    *reinterpret_cast<void**>(pool + 0x310) = fn;
    *reinterpret_cast<void**>(pool + 0x318) = arg;

    const std::int32_t num_threads = *reinterpret_cast<const std::int32_t*>(pool + 0x338);
    const bool deep = DeepXRayEnabled();
    bool sample = false;
    if (deep) {
        g_s5_xray.pool_workers.store(
            num_threads > 0 ? static_cast<std::uint32_t>(num_threads) : 0u,
            std::memory_order_relaxed);
        const std::uint64_t wave_idx = g_s5_xray.pool_waves.fetch_add(1ULL, std::memory_order_relaxed);
        sample = ((wave_idx & 63ULL) == 0ULL);
    }

    if (num_threads <= 0) {
        return;
    }

    FastPoolSync* sync = GetOrCreatePoolSync(pool);
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    if (sync && sync->use_fast) {
        sync->wave_sample_active = sample;
        if (deep) {
            g_s5_xray.pool_fast_waves.fetch_add(1ULL, std::memory_order_relaxed);
        }
        sync->dispatch_n.store(static_cast<std::uint32_t>(num_threads),
                               std::memory_order_relaxed);
        sync->remaining.store(num_threads, std::memory_order_release);
        sync->dispatch_gen.fetch_add(1ULL, std::memory_order_release);
        sync->wake_seq.fetch_add(1u, std::memory_order_seq_cst);
        if (sync->sleeping_workers.load(std::memory_order_seq_cst) > 0) {
            Common::AtomicNotifyAll(sync->wake_seq);
            if (deep) {
                g_s5_xray.pool_worker_futex_wakes.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }
    } else {
        if (sync) {
            sync->wave_sample_active = sample;
        }
        auto fn_rel = ResolveFn<SemaReleaseFn>(0x0044ac60ULL);
        for (std::int32_t i = num_threads - 1; i >= 0; --i) {
            fn_rel(WorkerSlotPtr(pool, i) + 0x28, 1);
        }
    }

    if (sample) {
        g_s5_xray.pool_samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.pool_dispatch_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

inline void WaitForWorkersCompletion(std::uint8_t* pool) noexcept {
    if (pool[0x341] == 0u) {
        return;
    }
    const std::int32_t num_threads = *reinterpret_cast<const std::int32_t*>(pool + 0x338);
    FastPoolSync* sync = FindPoolSyncFast(pool);
    const bool sample = sync ? sync->wave_sample_active : false;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    if (num_threads > 0) {
        if (sync && sync->use_fast) {
            if (sync->remaining.load(std::memory_order_acquire) != 0) {
                const std::uint64_t main_spin_ns = PoolMainWaitSpinNs();
                if (main_spin_ns > 0ULL) {
                    const std::uint64_t spin_start = NowNs();
                    std::uint32_t iter = 0u;
                    while (sync->remaining.load(std::memory_order_acquire) != 0) {
                        _mm_pause();
                        if ((++iter & 63u) == 0u) {
                            if (NowNs() - spin_start >= main_spin_ns) {
                                break;
                            }
                        }
                    }
                }
                if (sync->remaining.load(std::memory_order_acquire) != 0) {
                    sync->main_sleeping.fetch_add(1, std::memory_order_seq_cst);
                    std::int32_t rem = sync->remaining.load(std::memory_order_seq_cst);
                    if (rem != 0 && sample) {
                        g_s5_xray.pool_main_futex_waits.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                    while (rem != 0) {
                        Common::AtomicWait(sync->remaining, rem, std::memory_order_acquire);
                        rem = sync->remaining.load(std::memory_order_acquire);
                    }
                    sync->main_sleeping.fetch_sub(1, std::memory_order_release);
                }
            }
        } else {
            auto fn_acq = ResolveFn<SemaAcquireFn>(0x0044ac50ULL);
            void* comp_sema = pool + 0x330;
            for (std::int32_t i = 0; i < num_threads; ++i) {
                fn_acq(comp_sema);
            }
        }
    }

    *reinterpret_cast<std::uint16_t*>(pool + 0x340) = 0u; // m_gcPending = 0; m_isRunning = 0
    if (sync) {
        sync->wave_sample_active = false;
    }
    if (sample) {
        g_s5_xray.pool_wait_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

/// Fast worker wait: returns `true` if a new job wave arrived for `worker_idx`,
/// or `false` if `kill_flag` was raised.
inline bool FastWorkerWait(FastPoolSync* sync, int worker_idx, std::uint64_t& my_gen,
                           std::uint32_t& last_wake,
                           const std::atomic<std::uint8_t>* kill_flag) noexcept {
    for (;;) {
        if (kill_flag->load(std::memory_order_acquire) != 0u) {
            return false;
        }
        const std::uint64_t cur_gen = sync->dispatch_gen.load(std::memory_order_acquire);
        if (cur_gen != my_gen) {
            my_gen = cur_gen;
            last_wake = sync->wake_seq.load(std::memory_order_relaxed);
            if (static_cast<std::uint32_t>(worker_idx) <
                sync->dispatch_n.load(std::memory_order_relaxed)) {
                return true;
            }
            continue;
        }

        // Phase 1: brief user-space spin on >8-thread CPUs (0 us on <=8-thread CPUs so idle
        // Havok workers never steal cores from GXWorkers / DrawPipe / VkRecorder).
        const std::uint64_t worker_spin_ns = PoolWorkerSpinNs();
        if (worker_spin_ns > 0ULL) {
            const std::uint64_t spin_start = NowNs();
            std::uint32_t iter = 0u;
            bool ready = false;
            while (true) {
                if (kill_flag->load(std::memory_order_acquire) != 0u) {
                    return false;
                }
                if (sync->dispatch_gen.load(std::memory_order_acquire) != my_gen) {
                    ready = true;
                    break;
                }
                _mm_pause();
                if ((++iter & 63u) == 0u) {
                    if (NowNs() - spin_start >= worker_spin_ns) {
                        break;
                    }
                }
            }
            if (ready) {
                continue;
            }
        }

        // Phase 2: futex sleep (0% CPU burn during AdhocDraw, menus, loading, or FPS caps)
        sync->sleeping_workers.fetch_add(1, std::memory_order_seq_cst);
        const std::uint32_t seq = sync->wake_seq.load(std::memory_order_seq_cst);
        const bool woke_early =
            (kill_flag->load(std::memory_order_acquire) != 0u) ||
            (sync->dispatch_gen.load(std::memory_order_acquire) != my_gen) ||
            (seq != last_wake);
        if (!woke_early) {
            Common::AtomicWait(sync->wake_seq, seq, std::memory_order_acquire);
        }
        last_wake = sync->wake_seq.load(std::memory_order_relaxed);
        sync->sleeping_workers.fetch_sub(1, std::memory_order_release);
    }
}

[[gnu::always_inline]] inline void FastWorkerDone(FastPoolSync* sync) noexcept {
    if (sync->remaining.fetch_sub(1, std::memory_order_seq_cst) == 1) {
        if (sync->main_sleeping.load(std::memory_order_seq_cst) > 0) {
            Common::AtomicNotifyAll(sync->remaining);
        }
    }
}

inline void SpawnSingleWorker(std::uint8_t* pool, FastPoolSync* sync, std::int32_t idx) noexcept {
    std::uint8_t* w = WorkerSlotPtr(pool, idx);
    *reinterpret_cast<void**>(w + 0x00) = pool;
    *reinterpret_cast<std::int32_t*>(w + 0x18) = idx + 1;
    *reinterpret_cast<std::int32_t*>(w + 0x1c) = idx + 1;
    reinterpret_cast<std::atomic<std::uint8_t>*>(w + 0x20)->store(0u, std::memory_order_relaxed);
    w[0x21] = 0u;
    if (sync && idx >= 0 && static_cast<std::size_t>(idx) < kMaxHkWorkers) {
        sync->worker_start_gen[idx].store(sync->dispatch_gen.load(std::memory_order_acquire),
                                          std::memory_order_release);
    }
    auto fn_start = ResolveFn<ThreadStartFn>(0x00438840ULL);
    const char* name = *reinterpret_cast<const char* const*>(pool + 0x348);
    const std::uint32_t stack_sz = *reinterpret_cast<const std::uint32_t*>(pool + 0x350);
    fn_start(w + 0x08, reinterpret_cast<void*>(ResolveVma(kVmaHkWorkerEntry)), w, name, stack_sz);
}

inline void StopSingleWorker(std::uint8_t* pool, FastPoolSync* sync, std::int32_t idx) noexcept {
    std::uint8_t* w = WorkerSlotPtr(pool, idx);
    reinterpret_cast<std::atomic<std::uint8_t>*>(w + 0x20)->store(1u, std::memory_order_release);
    if (sync && sync->use_fast) {
        sync->wake_seq.fetch_add(1u, std::memory_order_seq_cst);
        Common::AtomicNotifyAll(sync->wake_seq);
    } else {
        ResolveFn<SemaReleaseFn>(0x0044ac60ULL)(w + 0x28, 1);
    }
    ResolveFn<ThreadJoinFn>(0x004387e0ULL)(w + 0x08);
}

} // namespace

void SetHavokPoolFastSyncEligible(bool eligible) noexcept {
    g_hk_pool_fast_eligible.store(eligible, std::memory_order_release);
}

Stage5XRaySnapshot ConsumeStage5XRaySnapshot() noexcept {
    Stage5XRaySnapshot out{};
    out.pool_waves              = g_s5_xray.pool_waves.exchange(0ULL, std::memory_order_relaxed);
    out.pool_fast_waves         = g_s5_xray.pool_fast_waves.exchange(0ULL, std::memory_order_relaxed);
    out.pool_samples            = g_s5_xray.pool_samples.exchange(0ULL, std::memory_order_relaxed);
    out.pool_dispatch_ns        = g_s5_xray.pool_dispatch_ns.exchange(0ULL, std::memory_order_relaxed);
    out.pool_wait_ns            = g_s5_xray.pool_wait_ns.exchange(0ULL, std::memory_order_relaxed);
    out.pool_worker_futex_wakes = g_s5_xray.pool_worker_futex_wakes.exchange(0ULL, std::memory_order_relaxed);
    out.pool_main_futex_waits   = g_s5_xray.pool_main_futex_waits.exchange(0ULL, std::memory_order_relaxed);
    out.pool_workers            = g_s5_xray.pool_workers.load(std::memory_order_relaxed);

    out.hkb_samples      = g_s5_xray.hkb_samples.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_pre_ns       = g_s5_xray.hkb_pre_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_char_ns      = g_s5_xray.hkb_char_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_add_ns       = g_s5_xray.hkb_add_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_post_ns      = g_s5_xray.hkb_post_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_wave_disp_ns = g_s5_xray.hkb_wave_disp_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_wave_main_ns = g_s5_xray.hkb_wave_main_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_wave_wait_ns = g_s5_xray.hkb_wave_wait_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_waves_tot    = g_s5_xray.hkb_waves_tot.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_post_ae30_ns = g_s5_xray.hkb_post_ae30_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_post_cc20_ns = g_s5_xray.hkb_post_cc20_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_post_b380_ns = g_s5_xray.hkb_post_b380_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_post_cdb0_ns = g_s5_xray.hkb_post_cdb0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_post_lst_ns  = g_s5_xray.hkb_post_lst_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_p992_cnt     = g_s5_xray.hkb_p992_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_p992_ns      = g_s5_xray.hkb_p992_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_p992_hot_vt  = g_s5_xray.hkb_p992_hot_vt.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_rag_ns    = g_s5_xray.hkb_sm_rag_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_cc_l1_ns  = g_s5_xray.hkb_sm_cc_l1_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_cc_ph_ns  = g_s5_xray.hkb_sm_cc_ph_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_cc_l2_ns  = g_s5_xray.hkb_sm_cc_l2_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_foot_ns   = g_s5_xray.hkb_sm_foot_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_hand_ns   = g_s5_xray.hkb_sm_hand_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_dock_ns   = g_s5_xray.hkb_sm_dock_ns.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_cc_cnt    = g_s5_xray.hkb_sm_cc_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_foot_cnt  = g_s5_xray.hkb_sm_foot_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_cc_vt     = g_s5_xray.hkb_sm_cc_vt.exchange(0ULL, std::memory_order_relaxed);
    out.hkb_sm_phys_vt   = g_s5_xray.hkb_sm_phys_vt.exchange(0ULL, std::memory_order_relaxed);

    out.dlev_main_waits  = g_s5_xray.dlev_main_waits.exchange(0ULL, std::memory_order_relaxed);
    out.dlev_main_fast   = g_s5_xray.dlev_main_fast.exchange(0ULL, std::memory_order_relaxed);
    out.dlev_main_spin   = g_s5_xray.dlev_main_spin.exchange(0ULL, std::memory_order_relaxed);
    out.dlev_main_cond   = g_s5_xray.dlev_main_cond.exchange(0ULL, std::memory_order_relaxed);
    out.dlev_main_ns     = g_s5_xray.dlev_main_ns.exchange(0ULL, std::memory_order_relaxed);
    out.dlev_wrk_spin    = g_s5_xray.dlev_wrk_spin.exchange(0ULL, std::memory_order_relaxed);
    out.dlev_wrk_cond    = g_s5_xray.dlev_wrk_cond.exchange(0ULL, std::memory_order_relaxed);
    for (std::size_t i = 0; i < Stage5XRaySnapshot::kMaxDlEvCallers; ++i) {
        out.dlev_callers[i].caller_vma =
            g_s5_xray.dlev_callers[i].caller_vma.exchange(0ULL, std::memory_order_relaxed);
        out.dlev_callers[i].waits =
            g_s5_xray.dlev_callers[i].waits.exchange(0ULL, std::memory_order_relaxed);
        out.dlev_callers[i].ns =
            g_s5_xray.dlev_callers[i].ns.exchange(0ULL, std::memory_order_relaxed);
    }

    out.dlpool_sync_flushes = g_s5_xray.dlpool_sync_flushes.exchange(0ULL, std::memory_order_relaxed);
    out.dlpool_q_sum        = g_s5_xray.dlpool_q_sum.exchange(0ULL, std::memory_order_relaxed);
    out.dlpool_main_helped  = g_s5_xray.dlpool_main_helped.exchange(0ULL, std::memory_order_relaxed);
    out.dlpool_wakes_sent   = g_s5_xray.dlpool_wakes_sent.exchange(0ULL, std::memory_order_relaxed);

    out.lua_samples  = g_s5_xray.lua_samples.exchange(0ULL, std::memory_order_relaxed);
    out.lua_1312_ns  = g_s5_xray.lua_1312_ns.exchange(0ULL, std::memory_order_relaxed);
    out.lua_1339_ns  = g_s5_xray.lua_1339_ns.exchange(0ULL, std::memory_order_relaxed);
    out.lua_12f0_ns  = g_s5_xray.lua_12f0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.lua_1322_ns  = g_s5_xray.lua_1322_ns.exchange(0ULL, std::memory_order_relaxed);
    out.lua_13c6_ns  = g_s5_xray.lua_13c6_ns.exchange(0ULL, std::memory_order_relaxed);
    out.lua_free_ns  = g_s5_xray.lua_free_ns.exchange(0ULL, std::memory_order_relaxed);
    out.lua_13d3_ns  = g_s5_xray.lua_13d3_ns.exchange(0ULL, std::memory_order_relaxed);
    out.emevd_events      = g_s5_xray.emevd_events.exchange(0ULL, std::memory_order_relaxed);
    out.emevd_groups      = g_s5_xray.emevd_groups.exchange(0ULL, std::memory_order_relaxed);
    out.emevd_hot_vt      = g_s5_xray.emevd_hot_vt.exchange(0ULL, std::memory_order_relaxed);
    out.emevd_conds       = g_s5_xray.emevd_conds.exchange(0ULL, std::memory_order_relaxed);
    out.emevd_cond_hot_vt = g_s5_xray.emevd_cond_hot_vt.exchange(0ULL, std::memory_order_relaxed);
    out.eflag_hits        = g_s5_xray.eflag_hits.exchange(0ULL, std::memory_order_relaxed);
    out.eflag_total       = g_s5_xray.eflag_total.exchange(0ULL, std::memory_order_relaxed);
    for (std::size_t i = 0; i < Stage5XRaySnapshot::kMaxEmevdCondVts; ++i) {
        out.emevd_cond_vts[i].vt_vma =
            g_s5_xray.emevd_cond_vts[i].vt_vma.exchange(0ULL, std::memory_order_relaxed);
        out.emevd_cond_vts[i].count =
            g_s5_xray.emevd_cond_vts[i].count.exchange(0ULL, std::memory_order_relaxed);
    }

    out.wcm_samples       = g_s5_xray.wcm_samples.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_n_act         = g_s5_xray.wcm_n_act.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_n_lod         = g_s5_xray.wcm_n_lod.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_n_dorm        = g_s5_xray.wcm_n_dorm.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_build_ns      = g_s5_xray.wcm_build_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_sort_ns       = g_s5_xray.wcm_sort_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_wait0_ns      = g_s5_xray.wcm_wait0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_pre_ns     = g_s5_xray.wcm_w1_pre_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_kick_ns    = g_s5_xray.wcm_w1_kick_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_wake_ns    = g_s5_xray.wcm_w1_wake_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_p0_ns      = g_s5_xray.wcm_w1_p0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_rest_ns    = g_s5_xray.wcm_w1_rest_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_mcnt       = g_s5_xray.wcm_w1_mcnt.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_wait_ns    = g_s5_xray.wcm_w1_wait_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w1_post_ns    = g_s5_xray.wcm_w1_post_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_p2_ns         = g_s5_xray.wcm_p2_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_hkb_ns        = g_s5_xray.wcm_hkb_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_wait2_ns      = g_s5_xray.wcm_wait2_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_pre_ns     = g_s5_xray.wcm_w3_pre_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_kick_ns    = g_s5_xray.wcm_w3_kick_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_wake_ns    = g_s5_xray.wcm_w3_wake_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_p0_ns      = g_s5_xray.wcm_w3_p0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_rest_ns    = g_s5_xray.wcm_w3_rest_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_mcnt       = g_s5_xray.wcm_w3_mcnt.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_w3_wait_ns    = g_s5_xray.wcm_w3_wait_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_tail_kick_ns  = g_s5_xray.wcm_tail_kick_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_vtf8_ns       = g_s5_xray.wcm_vtf8_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_vtf8_1a4d_ns  = g_s5_xray.wcm_vtf8_1a4d_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_vtf8_1515_ns  = g_s5_xray.wcm_vtf8_1515_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_vtf8_speff_ns = g_s5_xray.wcm_vtf8_speff_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_vtf8_tail_ns  = g_s5_xray.wcm_vtf8_tail_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wcm_vt110_ns      = g_s5_xray.wcm_vt110_ns.exchange(0ULL, std::memory_order_relaxed);

    out.nvm_samples       = g_s5_xray.nvm_samples.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_blk_ns        = g_s5_xray.nvm_blk_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_ns         = g_s5_xray.nvm_ai_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_mt         = g_s5_xray.nvm_ai_mt.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_sec        = g_s5_xray.nvm_ai_sec.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_dirty      = g_s5_xray.nvm_ai_dirty.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_rr_ns      = g_s5_xray.nvm_ai_rr_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_sil_ns     = g_s5_xray.nvm_ai_sil_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_path_ns    = g_s5_xray.nvm_ai_path_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_ai_chr_ns     = g_s5_xray.nvm_ai_chr_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_frust_ns      = g_s5_xray.nvm_frust_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_s34b0_ns      = g_s5_xray.nvm_s34b0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_s8ad0_ns      = g_s5_xray.nvm_s8ad0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_dbgloop_ns    = g_s5_xray.nvm_dbgloop_ns.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_dbg_tot       = g_s5_xray.nvm_dbg_tot.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_dbg_called    = g_s5_xray.nvm_dbg_called.exchange(0ULL, std::memory_order_relaxed);
    out.nvm_tail_ns       = g_s5_xray.nvm_tail_ns.exchange(0ULL, std::memory_order_relaxed);

    out.wai_samples       = g_s5_xray.wai_samples.exchange(0ULL, std::memory_order_relaxed);
    out.wai_sub_cnt       = g_s5_xray.wai_sub_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.wai_act_cnt       = g_s5_xray.wai_act_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.wai_d41d0_ns      = g_s5_xray.wai_d41d0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wai_b9230_ns      = g_s5_xray.wai_b9230_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wai_b9230_cnt     = g_s5_xray.wai_b9230_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.wai_tmr_ns        = g_s5_xray.wai_tmr_ns.exchange(0ULL, std::memory_order_relaxed);
    out.wai_vt10_ns       = g_s5_xray.wai_vt10_ns.exchange(0ULL, std::memory_order_relaxed);

    out.rag_d3c5_ns       = g_s5_xray.rag_d3c5_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_d3c5_cnt      = g_s5_xray.rag_d3c5_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.rag_df90_ns       = g_s5_xray.rag_df90_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_df90_cnt      = g_s5_xray.rag_df90_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.rag_11040_ns      = g_s5_xray.rag_11040_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_11040_cnt     = g_s5_xray.rag_11040_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.rag_11650_ns      = g_s5_xray.rag_11650_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_11650_cnt     = g_s5_xray.rag_11650_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f5e0_ns       = g_s5_xray.rag_f5e0_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f5e0_cnt      = g_s5_xray.rag_f5e0_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f5e0_blend    = g_s5_xray.rag_f5e0_blend.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_ns       = g_s5_xray.rag_f450_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_cnt      = g_s5_xray.rag_f450_cnt.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_map_ns   = g_s5_xray.rag_f450_map_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_syn_ns   = g_s5_xray.rag_f450_syn_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_lp_ns    = g_s5_xray.rag_f450_lp_ns.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_skip     = g_s5_xray.rag_f450_skip.exchange(0ULL, std::memory_order_relaxed);
    out.rag_f450_act      = g_s5_xray.rag_f450_act.exchange(0ULL, std::memory_order_relaxed);
    return out;
}

extern "C" {

// ============================================================================
// [42] 0x0423810 (98 B) — hkCpuJobThreadPool::addThread
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_AddThread(void* pool_ptr) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    FastPoolSync* sync = GetOrCreatePoolSync(pool);
    const std::int32_t idx = *reinterpret_cast<std::int32_t*>(pool + 0x338);
    SpawnSingleWorker(pool, sync, idx);
    *reinterpret_cast<std::int32_t*>(pool + 0x338) = idx + 1;
}

// ============================================================================
// [43] 0x0423880 (68 B) — hkCpuJobThreadPool::removeThread
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_RemoveThread(void* pool_ptr) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    const std::int32_t idx = *reinterpret_cast<std::int32_t*>(pool + 0x338) - 1;
    *reinterpret_cast<std::int32_t*>(pool + 0x338) = idx;
    StopSingleWorker(pool, FindPoolSyncFast(pool), idx);
}

// ============================================================================
// [44] 0x04238d0 (94 B) — hkCpuJobThreadPool::processWorkLoad
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_ProcessWorkLoad(void* pool_ptr, void* fn, void* arg) noexcept {
    DispatchWorkers(static_cast<std::uint8_t*>(pool_ptr), fn, arg);
}

// ============================================================================
// [45] 0x0423930 (94 B) — hkCpuJobThreadPool::processAllJobs
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_ProcessAllJobs(void* pool_ptr, void* queue,
                                               int /*job_type*/) noexcept {
    DispatchWorkers(static_cast<std::uint8_t*>(pool_ptr),
                    reinterpret_cast<void*>(ResolveVma(kVmaHkProcAllJobsThunk)), queue);
}

// ============================================================================
// [46] 0x04239a0 (110 B) — hkCpuJobThreadPool::processJobQueue
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_ProcessJobQueue(void* pool_ptr, void* queue,
                                                int job_type) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    *reinterpret_cast<void**>(pool + 0x320) = queue;
    *reinterpret_cast<std::int32_t*>(pool + 0x328) = job_type;
    DispatchWorkers(pool, reinterpret_cast<void*>(ResolveVma(kVmaHkProcQueueThunk)), pool + 0x320);
}

// ============================================================================
// [47] 0x0423a20 (88 B) — hkCpuJobThreadPool::waitForCompletion
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_WaitForCompletion(void* pool_ptr) noexcept {
    WaitForWorkersCompletion(static_cast<std::uint8_t*>(pool_ptr));
}

// ============================================================================
// [48] 0x04234b0 (261 B) — hkCpuJobThreadPool::workerThreadLoop
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_WorkerLoop(void* pool_ptr, int worker_idx,
                                           void* thread_mem) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    std::uint8_t* w = WorkerSlotPtr(pool, worker_idx);
    auto* kill_flag = reinterpret_cast<std::atomic<std::uint8_t>*>(w + 0x20);
    std::uint8_t* clear_timers = w + 0x21;
    auto** timer_end = reinterpret_cast<void**>(w + 0x38);
    void* worker_sema = w + 0x28;
    void* comp_sema = pool + 0x330;

    FastPoolSync* sync = GetOrCreatePoolSync(pool);
    const bool use_fast = (sync != nullptr && sync->use_fast);

    std::uint64_t my_gen = 0ULL;
    std::uint32_t last_wake = 0u;
    if (use_fast && worker_idx >= 0 && static_cast<std::size_t>(worker_idx) < kMaxHkWorkers) {
        my_gen = sync->worker_start_gen[worker_idx].load(std::memory_order_acquire);
    }

    auto fn_acq = ResolveFn<SemaAcquireFn>(0x0044ac50ULL);
    auto fn_rel = ResolveFn<SemaReleaseFn>(0x0044ac60ULL);
    auto fn_reset_mon = ResolveFn<VoidPtrFn>(0x00437060ULL);
    auto fn_mem_sys = ResolveFn<MemSysGetFn>(0x00422da0ULL);

    auto wait_next = [&]() noexcept -> bool {
        if (use_fast) {
            return FastWorkerWait(sync, worker_idx, my_gen, last_wake, kill_flag);
        }
        fn_acq(worker_sema);
        return kill_flag->load(std::memory_order_acquire) == 0u;
    };

    while (wait_next()) {
        if (*clear_timers != 0u) {
            auto** mon_slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsMonitorGot);
            fn_reset_mon(*mon_slot);
            *timer_end = *reinterpret_cast<void**>(*mon_slot + 0x08);
            *clear_timers = 0u;
        }

        auto work_fn = *reinterpret_cast<WorkLoadFn*>(pool + 0x310);
        void* work_arg = *reinterpret_cast<void**>(pool + 0x318);
        work_fn(work_arg);

        {
            auto** mon_slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsMonitorGot);
            *timer_end = *reinterpret_cast<void**>(*mon_slot + 0x08);
        }

        if (pool[0x340] != 0u) {
            void* mem_sys = fn_mem_sys();
            auto* vtbl = *reinterpret_cast<void***>(mem_sys);
            reinterpret_cast<MemSysGcFn>(vtbl[0x68 / 8])(mem_sys, thread_mem);
        }

        if (use_fast) {
            FastWorkerDone(sync);
        } else {
            fn_rel(comp_sema, 1);
        }
    }
}

// ============================================================================
// [49] 0x0423610 (491 B) — hkCpuJobThreadPool::~hkCpuJobThreadPool
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_Dtor(void* pool_ptr) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    *reinterpret_cast<std::uintptr_t*>(pool) = ResolveVma(kVmaHkPoolVtbl);

    FastPoolSync* sync = FindPoolSyncFast(pool);
    if (pool[0x341] != 0u) {
        WaitForWorkersCompletion(pool);
    }

    const std::int32_t num_threads = *reinterpret_cast<const std::int32_t*>(pool + 0x338);
    if (num_threads > 0) {
        if (sync && sync->use_fast) {
            for (std::int32_t i = 0; i < num_threads; ++i) {
                reinterpret_cast<std::atomic<std::uint8_t>*>(WorkerSlotPtr(pool, i) + 0x20)
                    ->store(1u, std::memory_order_release);
            }
            sync->wake_seq.fetch_add(1u, std::memory_order_seq_cst);
            Common::AtomicNotifyAll(sync->wake_seq);
        } else {
            auto fn_rel = ResolveFn<SemaReleaseFn>(0x0044ac60ULL);
            for (std::int32_t i = 0; i < num_threads; ++i) {
                std::uint8_t* w = WorkerSlotPtr(pool, i);
                w[0x20] = 1u;
                fn_rel(w + 0x28, 1);
            }
        }
        auto fn_join = ResolveFn<ThreadJoinFn>(0x004387e0ULL);
        for (std::int32_t i = 0; i < num_threads; ++i) {
            fn_join(WorkerSlotPtr(pool, i) + 0x08);
        }
    }

    ReleasePoolSync(pool);

    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x00422150ULL)(nullptr);
    auto fn_sema_dtor = ResolveFn<SemaDtorFn>(0x0044ac40ULL);
    auto fn_thr_dtor = ResolveFn<ThreadDtorFn>(0x00438780ULL);
    fn_sema_dtor(pool + 0x330);
    for (std::int32_t i = static_cast<std::int32_t>(kMaxHkWorkers) - 1; i >= 0; --i) {
        std::uint8_t* w = WorkerSlotPtr(pool, i);
        fn_sema_dtor(w + 0x28);
        fn_thr_dtor(w + 0x08);
    }
}

// ============================================================================
// [50] 0x0423b70 (246 B) — hkCpuJobThreadPool::setNumThreads
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkCpuJobThreadPool_SetNumThreads(void* pool_ptr, int target_threads) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    const std::int32_t clamped = (target_threads > 11) ? 11 : target_threads;
    FastPoolSync* sync = GetOrCreatePoolSync(pool);

    std::int32_t cur = *reinterpret_cast<std::int32_t*>(pool + 0x338);
    while (cur < clamped) {
        SpawnSingleWorker(pool, sync, cur);
        cur = *reinterpret_cast<std::int32_t*>(pool + 0x338) + 1;
        *reinterpret_cast<std::int32_t*>(pool + 0x338) = cur;
    }
    while (cur > clamped) {
        --cur;
        *reinterpret_cast<std::int32_t*>(pool + 0x338) = cur;
        StopSingleWorker(pool, sync, cur);
        cur = *reinterpret_cast<std::int32_t*>(pool + 0x338);
    }
}

// ============================================================================
// [51] 0x094be20 (299 B) — hkbWorld::preCharUpdate
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbWorld_PreCharUpdate(void* char_info, void* character, void* world,
                                    float dt) noexcept {
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        dt = 0.0f;
    }
    const bool opt = NativeOptActive();
    if (!opt) {
        HkMonitorPush16(kVmaStrHkbCharBegin);
    }

    auto* ch = static_cast<std::uint8_t*>(character);
    void* graph = *reinterpret_cast<void**>(ch + 0x80);
    void* prop = *reinterpret_cast<void**>(ch + 0xb8);

    auto fn_notify = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, int)>(0x0094bf50ULL);
    auto fn_sync   = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x0099ae50ULL);
    using GraphUpdateFn = void (PS4_SYSV_ABI*)(void*, void*, float);

    if (world != nullptr) {
        fn_notify(world, ch, prop, 0);
        fn_sync(graph, char_info, prop);
        auto* gvtbl = *reinterpret_cast<void***>(graph);
        reinterpret_cast<GraphUpdateFn>(gvtbl[0x48 / 8])(graph, char_info, dt);
        fn_notify(world, ch, prop, 1);
    } else {
        fn_sync(graph, char_info, prop);
        auto* gvtbl = *reinterpret_cast<void***>(graph);
        reinterpret_cast<GraphUpdateFn>(gvtbl[0x48 / 8])(graph, char_info, dt);
    }

    fn_sync(graph, char_info, prop);
    if (void* p40 = *reinterpret_cast<void**>(ch + 0x40)) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x0098b410ULL)(p40, char_info);
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrHkbEnd);
    }
}

// ============================================================================
// [52] 0x094d040 (744 B) — hkbWorld::addNextJobs
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_HkbWorld_AddNextJobs(void* world_ptr, void* job_queue) noexcept {
    auto* world = static_cast<std::uint8_t*>(world_ptr);
    const std::int8_t state = *reinterpret_cast<const std::int8_t*>(world + 0x119);
    auto fn_add_job = ResolveFn<void (PS4_SYSV_ABI*)(void*, const void*, int)>(0x004210c0ULL);

    switch (state) {
        case 0:
            world[0x11a] = 0u;
            return 0u;

        case 1: {
            world[0x11a] = 1u;
            std::uint8_t* ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
            const std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
            alignas(16) std::uint8_t job[0x30];
            for (std::int32_t i = 0; i < n; ++i) {
                std::uint8_t* arr = *reinterpret_cast<std::uint8_t**>(ctx + 0x00);
                std::uint8_t* entry = arr + static_cast<std::size_t>(i) * 0x60u;
                std::uint8_t* ch = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
                const float ch_dt = BbCheats::IsWorldFreezeAbLive()
                                        ? 0.0f
                                        : *reinterpret_cast<const float*>(ch + 0xd8);
                job[0x00] = 0x02u;
                job[0x01] = 0x07u;
                job[0x02] = 0x02u;
                *reinterpret_cast<std::uint16_t*>(job + 0x04) = 0x0030u;
                *reinterpret_cast<std::uint16_t*>(job + 0x06) = 0xffffu;
                *reinterpret_cast<std::uint64_t*>(job + 0x08) = 0ULL;
                *reinterpret_cast<void**>(job + 0x10) = ch;
                *reinterpret_cast<void**>(job + 0x18) = entry;
                *reinterpret_cast<float*>(job + 0x20) = ch_dt;
                fn_add_job(job_queue, job, 1);
                ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
            }
            ++world[0x119];
            return 1u;
        }

        case 2: {
            world[0x11a] = 1u;
            std::uint8_t* ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
            const std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
            alignas(16) std::uint8_t job[0x10];
            for (std::int32_t i = 0; i < n; ++i) {
                job[0x00] = 0x00u;
                job[0x01] = 0x07u;
                job[0x02] = 0x02u;
                *reinterpret_cast<std::uint16_t*>(job + 0x04) = 0x0010u;
                *reinterpret_cast<std::uint16_t*>(job + 0x06) = 0xffffu;
                std::uint8_t* gen_base = *reinterpret_cast<std::uint8_t**>(ctx + 0x10);
                *reinterpret_cast<void**>(job + 0x08) =
                    gen_base + static_cast<std::size_t>(i) * 0x60u;
                fn_add_job(job_queue, job, 1);
                ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
            }
            ++world[0x119];
            return 1u;
        }

        case 3: {
            world[0x11a] = 0u;
            const bool sample = g_s5_xray.hkb_sample_active;
            const std::uint64_t tp0 = sample ? NowNs() : 0ULL;
            std::uint8_t* ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
            if (NativeOptActive()) {
                GameEngine_HkbWorld_PostPlugins(
                    world, *reinterpret_cast<void**>(ctx + 0x00),
                    *reinterpret_cast<void**>(ctx + 0x08),
                    *reinterpret_cast<const std::int32_t*>(ctx + 0x18),
                    *reinterpret_cast<const float*>(ctx + 0x1c));
            } else {
                ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::int32_t, float)>(0x0094ae30ULL)(
                    world, *reinterpret_cast<void**>(ctx + 0x00),
                    *reinterpret_cast<void**>(ctx + 0x08),
                    *reinterpret_cast<const std::int32_t*>(ctx + 0x18),
                    *reinterpret_cast<const float*>(ctx + 0x1c));
            }
            const std::uint64_t tp1 = sample ? NowNs() : 0ULL;
            ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::int32_t)>(0x0094cc20ULL)(
                world, *reinterpret_cast<void**>(ctx + 0x00), *reinterpret_cast<void**>(ctx + 0x08),
                *reinterpret_cast<const std::int32_t*>(ctx + 0x18));
            const std::uint64_t tp2 = sample ? NowNs() : 0ULL;
            ResolveFn<VoidPtrFn>(0x0094b380ULL)(world);
            const std::uint64_t tp3 = sample ? NowNs() : 0ULL;
            ResolveFn<VoidPtrFn>(0x0094cdb0ULL)(world);
            const std::uint64_t tp4 = sample ? NowNs() : 0ULL;
            if (world[0x130] == 2u) {
                world[0x130] = 1u;
            }
            if (void* p_f8 = *reinterpret_cast<void**>(world + 0xf8)) {
                auto* vtbl = *reinterpret_cast<void***>(p_f8);
                reinterpret_cast<VoidPtrFn>(vtbl[0x70 / 8])(p_f8);
            }
            const bool opt = NativeOptActive();
            if (!opt) {
                HkMonitorPush16(kVmaStrHkbPostBegin);
            }
            std::int32_t n_listeners = *reinterpret_cast<const std::int32_t*>(world + 0x38);
            if (n_listeners > 0) {
                std::int32_t n_chars = *reinterpret_cast<const std::int32_t*>(world + 0x28);
                using ListenerFn = void (PS4_SYSV_ABI*)(void*, void*, float);
                for (std::int32_t r14 = 0; r14 < n_listeners; ++r14) {
                    for (std::int32_t rbx = 0; rbx < n_chars; ++rbx) {
                        auto** chars = *reinterpret_cast<std::uint8_t***>(world + 0x20);
                        auto** listeners = *reinterpret_cast<void***>(world + 0x30);
                        void* listener = listeners[r14];
                        std::uint8_t* ch = chars[rbx];
                        auto* lvtbl = *reinterpret_cast<void***>(listener);
                        reinterpret_cast<ListenerFn>(lvtbl[0x48 / 8])(
                            listener, ch, *reinterpret_cast<const float*>(ch + 0xd8));
                        n_chars = *reinterpret_cast<const std::int32_t*>(world + 0x28);
                    }
                    n_listeners = *reinterpret_cast<const std::int32_t*>(world + 0x38);
                }
            }
            const std::uint64_t tp5 = sample ? NowNs() : 0ULL;
            if (sample) {
                g_s5_xray.hkb_post_ae30_ns.fetch_add(tp1 - tp0, std::memory_order_relaxed);
                g_s5_xray.hkb_post_cc20_ns.fetch_add(tp2 - tp1, std::memory_order_relaxed);
                g_s5_xray.hkb_post_b380_ns.fetch_add(tp3 - tp2, std::memory_order_relaxed);
                g_s5_xray.hkb_post_cdb0_ns.fetch_add(tp4 - tp3, std::memory_order_relaxed);
                g_s5_xray.hkb_post_lst_ns.fetch_add(tp5 - tp4, std::memory_order_relaxed);
            }
            if (!opt) {
                HkMonitorPush16(kVmaStrHkbEnd);
            }
            world[0x119] = 0u;
            return 0u;
        }

        default:
            ++world[0x119];
            return 1u;
    }
}

// ============================================================================
// [53] 0x094c490 (518 B) — hkbWorld::stepMultithreaded
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbWorld_StepMultithreaded(void* world_ptr, void* job_queue, void* thread_pool,
                                        float dt) noexcept {
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        dt = 0.0f;
    }
    if (g_main_thread_id_bits.load(std::memory_order_relaxed) == 0ULL) {
        g_main_thread_id_bits.store(CurrentThreadIdBits(), std::memory_order_relaxed);
    }
    std::uint8_t* prev_hkb_pool = g_active_hkb_pool;
    g_active_hkb_pool = static_cast<std::uint8_t*>(thread_pool);
    auto* world = static_cast<std::uint8_t*>(world_ptr);
    const bool opt = NativeOptActive();
    const bool sample =
        DeepXRayEnabled() &&
        ((g_s5_xray.hkb_calls.fetch_add(1ULL, std::memory_order_relaxed) & 63ULL) == 0ULL);
    g_s5_xray.hkb_sample_active = sample;

    if (!opt) {
        HkMonitorPush24(kVmaStrHkbStepBegin, kVmaStrHkbStepTag);
    }

    const std::uint64_t t_pre0 = sample ? NowNs() : 0ULL;
    ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0094c6a0ULL)(world, dt);
    const std::uint64_t t_pre1 = sample ? NowNs() : 0ULL;

    if (world[0x118] != 0u) {
        world[0x119] = 1u;
    } else {
        std::uint8_t* ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
        const std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        for (std::int32_t i = 0; i < n; ++i) {
            std::uint8_t* entry =
                *reinterpret_cast<std::uint8_t**>(ctx + 0x00) + static_cast<std::size_t>(i) * 0x60u;
            std::uint8_t* ch = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
            const float ch_dt = *reinterpret_cast<const float*>(ch + 0xd8);
            GameEngine_HkbWorld_PreCharUpdate(entry, ch, world, ch_dt);
            ctx = *reinterpret_cast<std::uint8_t**>(world + 0x100);
        }
        world[0x119] = 2u;
    }
    const std::uint64_t t_char1 = sample ? NowNs() : 0ULL;

    if (!opt) {
        HkMonitorPush16(kVmaStrHkbStepWave0);
    }

    using PoolProcAllFn = void (PS4_SYSV_ABI*)(void*, void*, int);
    using PoolWaitFn    = void (PS4_SYSV_ABI*)(void*);
    auto fn_queue_proc  = ResolveFn<void (PS4_SYSV_ABI*)(void*, int)>(0x00420880ULL);

    std::uint64_t add_ns = 0ULL;
    std::uint64_t post_ns = 0ULL;
    std::uint64_t disp_ns = 0ULL;
    std::uint64_t main_ns = 0ULL;
    std::uint64_t wait_ns = 0ULL;
    std::uint64_t waves = 0ULL;

    const std::uint64_t t_a0 = sample ? NowNs() : 0ULL;
    const std::int8_t st0 = *reinterpret_cast<const std::int8_t*>(world + 0x119);
    std::uint8_t has_jobs = GameEngine_HkbWorld_AddNextJobs(world, job_queue);
    if (sample) {
        const std::uint64_t dt_ns = NowNs() - t_a0;
        if (st0 == 3) post_ns += dt_ns;
        else add_ns += dt_ns;
    }

    if (has_jobs != 0u) {
        std::uint32_t wave = 0u;
        do {
            const std::uint64_t tw0 = sample ? NowNs() : 0ULL;
            auto* pool_vtbl = *reinterpret_cast<void***>(thread_pool);
            reinterpret_cast<PoolProcAllFn>(pool_vtbl[0x28 / 8])(thread_pool, job_queue, 0xf);
            const std::uint64_t tw1 = sample ? NowNs() : 0ULL;

            fn_queue_proc(job_queue, 1);
            const std::uint64_t tw2 = sample ? NowNs() : 0ULL;

            pool_vtbl = *reinterpret_cast<void***>(thread_pool);
            reinterpret_cast<PoolWaitFn>(pool_vtbl[0x40 / 8])(thread_pool);
            const std::uint64_t tw3 = sample ? NowNs() : 0ULL;

            if (sample) {
                disp_ns += (tw1 - tw0);
                main_ns += (tw2 - tw1);
                wait_ns += (tw3 - tw2);
            }
            ++waves;

            const std::uint32_t next_wave = wave + 1u;
            if (!opt) {
                if (wave == 0u) {
                    HkMonitorPush16(kVmaStrHkbStepWave1);
                } else if (next_wave == 2u) {
                    HkMonitorPush16(kVmaStrHkbStepWave2);
                }
            }
            wave = next_wave;

            const std::uint64_t ta0 = sample ? NowNs() : 0ULL;
            const std::int8_t st = *reinterpret_cast<const std::int8_t*>(world + 0x119);
            has_jobs = GameEngine_HkbWorld_AddNextJobs(world, job_queue);
            if (sample) {
                const std::uint64_t dt_ns = NowNs() - ta0;
                if (st == 3) post_ns += dt_ns;
                else add_ns += dt_ns;
            }
        } while (has_jobs != 0u);
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrHkbStepEnd);
    }
    g_active_hkb_pool = prev_hkb_pool;

    if (sample) {
        g_s5_xray.hkb_sample_active = false;
        g_s5_xray.hkb_samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.hkb_pre_ns.fetch_add(t_pre1 - t_pre0, std::memory_order_relaxed);
        g_s5_xray.hkb_char_ns.fetch_add(t_char1 - t_pre1, std::memory_order_relaxed);
        g_s5_xray.hkb_add_ns.fetch_add(add_ns, std::memory_order_relaxed);
        g_s5_xray.hkb_post_ns.fetch_add(post_ns, std::memory_order_relaxed);
        g_s5_xray.hkb_wave_disp_ns.fetch_add(disp_ns, std::memory_order_relaxed);
        g_s5_xray.hkb_wave_main_ns.fetch_add(main_ns, std::memory_order_relaxed);
        g_s5_xray.hkb_wave_wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
        g_s5_xray.hkb_waves_tot.fetch_add(waves, std::memory_order_relaxed);
    }
}

// ============================================================================
// [54] 0x0154a680 (263 B) — LuaEvent_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_LuaEvent_Update(float dt) noexcept {
    void* g1 = *GuestPtr<void*>(kVmaLuaGlobal1);
    if (!g1) {
        return;
    }
    auto** g2_ptr = GuestPtr<std::uint8_t*>(kVmaLuaGlobal2);
    if (!*g2_ptr) {
        return;
    }

    const bool sample =
        DeepXRayEnabled() &&
        ((g_s5_xray.lua_calls.fetch_add(1ULL, std::memory_order_relaxed) & 63ULL) == 0ULL);
    g_s5_xray.lua_sample_active = sample;

    struct LuaStepArg {
        std::uintptr_t vtbl;
        float dt;
        std::uint32_t pad;
    };
    const std::uintptr_t step_vtbl = ResolveVma(kVmaLuaStepArgVtbl);

    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    LuaStepArg arg1{step_vtbl, dt, 0u};
    if (NativeOptActive()) {
        GameEngine_LuaEvent_Sub1312ff0(g1, &arg1);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01312ff0ULL)(g1, &arg1);
    }
    const std::uint64_t t1 = sample ? NowNs() : 0ULL;

    std::uint8_t* g2 = *g2_ptr;
    if (!g2) {
        using AssertFn = void (PS4_SYSV_ABI*)(void*, int, void*, void*);
        ResolveFn<AssertFn>(0x020b55b0ULL)(GuestPtr<void>(kVmaStrLuaErrFile), 0xb1,
                                           GuestPtr<void>(kVmaStrLuaErrExpr),
                                           GuestPtr<void>(kVmaStrLuaErrFunc));
        g2 = *g2_ptr;
    }

    LuaStepArg arg2{step_vtbl, dt, 0u};
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x013c6360ULL)(g2, &arg2);
    const std::uint64_t t2 = sample ? NowNs() : 0ULL;

    // Drain intrusive deferred-free list at `[g2 + 0x70]`
    std::uint8_t* list = *reinterpret_cast<std::uint8_t**>(g2 + 0x70);
    std::uint8_t* sentinel = *reinterpret_cast<std::uint8_t**>(list + 0x10);
    std::uint8_t* node = *reinterpret_cast<std::uint8_t**>(sentinel);
    *reinterpret_cast<void**>(sentinel) = sentinel;
    sentinel = *reinterpret_cast<std::uint8_t**>(list + 0x10);
    *reinterpret_cast<void**>(sentinel + 0x08) = sentinel;
    *reinterpret_cast<std::uint64_t*>(list + 0x18) = 0ULL;

    using FreeFn = void (PS4_SYSV_ABI*)(void*, void*);
    while (node != *reinterpret_cast<std::uint8_t**>(list + 0x10)) {
        std::uint8_t* next = *reinterpret_cast<std::uint8_t**>(node);
        void* alloc = *reinterpret_cast<void**>(list + 0x20);
        auto* avtbl = *reinterpret_cast<void***>(alloc);
        reinterpret_cast<FreeFn>(avtbl[0x70 / 8])(alloc, node);
        node = next;
    }
    const std::uint64_t t3 = sample ? NowNs() : 0ULL;

    ResolveFn<void (PS4_SYSV_ABI*)()>(0x013d3030ULL)();
    const std::uint64_t t4 = sample ? NowNs() : 0ULL;

    if (sample) {
        g_s5_xray.lua_sample_active = false;
        g_s5_xray.lua_samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.lua_1312_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        g_s5_xray.lua_13c6_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
        g_s5_xray.lua_free_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
        g_s5_xray.lua_13d3_ns.fetch_add(t4 - t3, std::memory_order_relaxed);
    }
}

// ============================================================================
// [58] 0x01312ff0 (337 B) — LuaEvent_Sub1312ff0 (99% of LuaEvent)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LuaEvent_Sub1312ff0(void* obj_ptr, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(obj_ptr);
    const bool sample = g_s5_xray.lua_sample_active;

    if (void* p08 = *reinterpret_cast<void**>(self + 0x08)) {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01339b50ULL)(p08, step_arg);
        const std::uint64_t t1 = sample ? NowNs() : 0ULL;

        auto** g3_ptr = GuestPtr<void*>(kVmaLuaGlobal3);
        void* g3 = *g3_ptr;
        if (!g3) {
            using AssertFn = void (PS4_SYSV_ABI*)(void*, int, void*, void*);
            ResolveFn<AssertFn>(0x020b55b0ULL)(GuestPtr<void>(kVmaStrLuaErrFile), 0xb1,
                                               GuestPtr<void>(kVmaStrLuaErrExpr),
                                               GuestPtr<void>(kVmaStrLuaErrFunc2));
            g3 = *g3_ptr;
        }
        if (NativeOptActive()) {
            GameEngine_Emevd_Step(g3, step_arg);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x012f0f90ULL)(g3, step_arg);
        }
        const std::uint64_t t2 = sample ? NowNs() : 0ULL;

        if (void* p00 = *reinterpret_cast<void**>(self + 0x00)) {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x01322970ULL)(
                p00, *reinterpret_cast<void**>(self + 0x08), step_arg);
        }
        const std::uint64_t t3 = sample ? NowNs() : 0ULL;

        if (sample) {
            g_s5_xray.lua_1339_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
            g_s5_xray.lua_12f0_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
            g_s5_xray.lua_1322_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
        }
    }

    float timer = *reinterpret_cast<const float*>(self + 0x28);
    if (timer > 0.0f) {
        timer -= *reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(step_arg) + 0x08);
        *reinterpret_cast<float*>(self + 0x28) = timer;
        if (0.0f >= timer) {
            *reinterpret_cast<std::uint32_t*>(self + 0x28) = 0u;
            const std::uint32_t base_id = *reinterpret_cast<const std::uint32_t*>(self + 0x2c);
            std::uint32_t param_id = 0x3e8u + base_id;
            auto* g4 = *GuestPtr<std::uint8_t*>(kVmaLuaGlobal4);

            struct ParamFinder {
                std::uintptr_t vtbl;
                std::int32_t idx;
                std::uint32_t pad;
                const std::uint32_t* row;
            };
            ParamFinder finder{ResolveVma(kVmaLuaParamFinderVtbl), -1, 0u, nullptr};
            ResolveFn<void (PS4_SYSV_ABI*)(void*, std::uint32_t)>(0x01f26b40ULL)(&finder, param_id);

            std::uint64_t hi = 0xffffffff00000000ULL;
            if (finder.row != nullptr) {
                param_id = finder.row[1];
                hi = static_cast<std::uint64_t>(finder.row[2]) << 32;
            }
            *reinterpret_cast<std::uint64_t*>(g4 + 0x1528) =
                static_cast<std::uint64_t>(param_id) | hi;
            ResolveFn<void (PS4_SYSV_ABI*)(std::uint32_t, std::uint32_t, int)>(0x0146c5a0ULL)(
                *reinterpret_cast<const std::uint32_t*>(self + 0x2c), 0u, 1);
        }
    }
}

// ============================================================================
// [59] 0x0094ae30 (659 B) — HkbWorld_PostPlugins (95% of hkbWorld Post)
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbWorld_PostPlugins(void* world_ptr, void* char_infos, void* poses,
                                  std::int32_t count, float dt) noexcept {
    auto* world = static_cast<std::uint8_t*>(world_ptr);
    const std::int32_t n_plugins = *reinterpret_cast<const std::int32_t*>(world + 0x18);
    if (n_plugins <= 0) {
        return;
    }

    auto lifo_alloc = [](std::int32_t bytes) noexcept -> void* {
        auto* lifo = *GuestTlsSlot<std::uint8_t*>(kVmaTlsHkThreadMemGot);
        const std::int32_t aligned = (bytes + 0x7f) & ~0x7f;
        if (aligned <= *reinterpret_cast<const std::int32_t*>(lifo + 0x10)) {
            auto* cur = *reinterpret_cast<std::uint8_t**>(lifo + 0x18);
            auto* next = cur + static_cast<std::ptrdiff_t>(aligned);
            if (next <= *reinterpret_cast<std::uint8_t* const*>(lifo + 0x20)) {
                *reinterpret_cast<std::uint8_t**>(lifo + 0x18) = next;
                return cur;
            }
        }
        return ResolveFn<void* (PS4_SYSV_ABI*)(void*, std::int32_t)>(0x00437420ULL)(lifo, aligned);
    };
    auto lifo_free = [](void* ptr, std::int32_t bytes) noexcept {
        auto* lifo = *GuestTlsSlot<std::uint8_t*>(kVmaTlsHkThreadMemGot);
        const std::int32_t aligned = (bytes + 0x7f) & ~0x7f;
        if (aligned <= *reinterpret_cast<const std::int32_t*>(lifo + 0x10)) {
            auto* p = static_cast<std::uint8_t*>(ptr);
            if (p + static_cast<std::ptrdiff_t>(aligned) ==
                    *reinterpret_cast<std::uint8_t* const*>(lifo + 0x18) &&
                *reinterpret_cast<void* const*>(lifo + 0x28) != ptr) {
                *reinterpret_cast<void**>(lifo + 0x18) = ptr;
                return;
            }
        }
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(0x004377f0ULL)(lifo, ptr, aligned);
    };

    const std::int32_t plugins_bytes = n_plugins * 8;
    auto** plugins_copy = static_cast<void**>(lifo_alloc(plugins_bytes));
    auto** src_plugins = *reinterpret_cast<void***>(world + 0x10);
    for (std::int32_t i = 0; i < n_plugins; ++i) {
        plugins_copy[i] = src_plugins[i];
    }

    struct alignas(8) CharMapCtx {
        void* map_data;          // +0x00
        std::int32_t map_size;   // +0x08
        std::int32_t map_mask;   // +0x0c
        void** arr_data;         // +0x10
        std::int32_t arr_size;   // +0x18
        std::int32_t arr_cap;    // +0x1c
        std::uint8_t flag;       // +0x20
        std::uint8_t pad[7];
    };
    CharMapCtx map_ctx{};
    ResolveFn<VoidPtrFn>(0x009973d0ULL)(&map_ctx);

    struct CharEntry {
        void* character;
        void* pose_ptr;
        void* info_ptr;
    };
    const std::int32_t entries_bytes = count * 0x18;
    auto* entries = static_cast<CharEntry*>(lifo_alloc(entries_bytes));

    auto* base_alloc = GuestPtr<void>(kVmaHkBaseAlloc);
    auto fn_arr_grow = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(0x00419100ULL);
    auto fn_map_ins  = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*)>(0x024c7b90ULL);

    auto* ci = static_cast<std::uint8_t*>(char_infos);
    auto* po = static_cast<std::uint8_t*>(poses);
    for (std::int32_t i = 0; i < count; ++i) {
        CharEntry* e = &entries[i];
        void* ch = *reinterpret_cast<void**>(ci);
        e->info_ptr = ci;
        e->pose_ptr = po;
        e->character = ch;
        const std::int32_t cap = map_ctx.arr_cap & 0x3fffffff;
        if (map_ctx.arr_size == cap) {
            fn_arr_grow(base_alloc, &map_ctx.arr_data, 8);
        }
        map_ctx.arr_data[map_ctx.arr_size++] = e;
        fn_map_ins(&map_ctx, base_alloc, ch, e->pose_ptr);
        ci += 0x60;
        po += 0x10;
    }

    if (NativeOptActive()) {
        GameEngine_HkbWorld_StepPluginList(&map_ctx, plugins_copy, n_plugins, dt);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void**, std::int32_t, float)>(0x009923e0ULL)(
            &map_ctx, plugins_copy, n_plugins, dt);
    }

    lifo_free(entries, entries_bytes);
    map_ctx.arr_size = 0;
    if (map_ctx.arr_cap >= 0) {
        auto* avtbl = *reinterpret_cast<void***>(base_alloc);
        using FreeCapFn = void (PS4_SYSV_ABI*)(void*, void*, std::int32_t);
        reinterpret_cast<FreeCapFn>(avtbl[0x28 / 8])(base_alloc, map_ctx.arr_data,
                                                     map_ctx.arr_cap * 8);
    }
    map_ctx.arr_data = nullptr;
    map_ctx.arr_cap = static_cast<std::int32_t>(0x80000000u);
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x024c82d0ULL)(&map_ctx, base_alloc);
    ResolveFn<VoidPtrFn>(0x024c7ac0ULL)(&map_ctx);
    lifo_free(plugins_copy, plugins_bytes);
}

// ============================================================================
// [60] 0x009923e0 (74 B) — HkbWorld_StepPluginList
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbWorld_StepPluginList(void* char_map, void** items, std::int32_t count,
                                     float dt) noexcept {
    const bool sample = g_s5_xray.hkb_sample_active;
    using PluginStepFn = void (PS4_SYSV_ABI*)(void*, void*, float);
    std::uint64_t best_ns = 0ULL;
    std::uint64_t best_vt = 0ULL;
    const std::uint64_t t_all0 = sample ? NowNs() : 0ULL;

    const bool opt = NativeOptActive();
    const std::uintptr_t vt_rag  = ResolveVma(kVmaVtblSmRagdoll);
    const std::uintptr_t vt_cc   = ResolveVma(kVmaVtblSmCharCtrl);
    const std::uintptr_t vt_foot = ResolveVma(kVmaVtblSmFootIk);
    const std::uintptr_t vt_hand = ResolveVma(kVmaVtblSmHandIk);
    const std::uintptr_t vt_hfix = ResolveVma(kVmaVtblSmHandIkFixup);
    const std::uintptr_t vt_dock = ResolveVma(kVmaVtblSmDocking);

    for (std::int32_t i = 0; i < count; ++i) {
        void* obj = items[i];
        if (!obj) {
            continue;
        }
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        auto* vtbl = *reinterpret_cast<void***>(obj);
        const auto vt_addr = reinterpret_cast<std::uintptr_t>(vtbl);
        if (opt) {
            if (vt_addr == vt_cc) {
                GameEngine_HkbSceneMod_CharCtrl(obj, char_map, dt);
            } else if (vt_addr == vt_rag) {
                GameEngine_HkbSceneMod_Ragdoll(obj, char_map, dt);
            } else if (vt_addr == vt_foot) {
                GameEngine_HkbSceneMod_FootIk(obj, char_map, dt);
            } else if (vt_addr == vt_hand) {
                GameEngine_HkbSceneMod_HandIk(obj, char_map, dt);
            } else if (vt_addr == vt_hfix) {
                GameEngine_HkbSceneMod_HandIkFixup(obj, char_map, dt);
            } else if (vt_addr == vt_dock) {
                GameEngine_HkbSceneMod_Docking(obj, char_map, dt);
            } else {
                reinterpret_cast<PluginStepFn>(vtbl[0x28 / 8])(obj, char_map, dt);
            }
        } else {
            reinterpret_cast<PluginStepFn>(vtbl[0x28 / 8])(obj, char_map, dt);
        }
        if (sample) {
            const std::uint64_t d = NowNs() - t0;
            if (d >= best_ns) {
                best_ns = d;
                if (g_ge_image_base != 0 && vt_addr >= g_ge_image_base) {
                    best_vt = static_cast<std::uint64_t>(vt_addr - g_ge_image_base);
                }
            }
        }
    }

    if (sample) {
        g_s5_xray.hkb_p992_cnt.fetch_add(count > 0 ? static_cast<std::uint64_t>(count) : 0ULL,
                                         std::memory_order_relaxed);
        g_s5_xray.hkb_p992_ns.fetch_add(NowNs() - t_all0, std::memory_order_relaxed);
        if (best_vt != 0ULL) {
            g_s5_xray.hkb_p992_hot_vt.store(best_vt, std::memory_order_relaxed);
        }
    }
}

// ============================================================================
// [61] 0x012ee1f0 (15 B) — EmevdEvent_UpdateThunk (0x5366880 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdEvent_UpdateThunk(void* ev, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(ev);
    if (NativeOptActive()) {
        GameEngine_EmevdEvent_EvalCondGroups(self + 0x30, step_arg, ev);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x012ec380ULL)(self + 0x30, step_arg, ev);
    }
}

// ============================================================================
// [62] 0x012ec380 (280 B) — EmevdEvent_EvalCondGroups
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdEvent_EvalCondGroups(void* cond_mgr, void* step_arg, void* ev) noexcept {
    auto* mgr = static_cast<std::uint8_t*>(cond_mgr);
    auto* head = *reinterpret_cast<std::uint8_t**>(mgr + 0x08);
    if (!head) {
        return;
    }

    const bool sample = g_s5_xray.lua_sample_active;
    std::uint64_t grp_cnt = 0ULL;
    std::uint64_t last_vt = 0ULL;

    const bool opt = NativeOptActive();
    const std::uintptr_t vt_cond_grp = ResolveVma(0x0531c970ULL);
    using CondEvalFn = void (PS4_SYSV_ABI*)(void*, void*, void*);
    for (std::uint8_t* node = head; node != nullptr;
         node = *reinterpret_cast<std::uint8_t**>(node + 0x20)) {
        auto* vtbl = *reinterpret_cast<void***>(node);
        const auto vt = reinterpret_cast<std::uintptr_t>(vtbl);
        if (sample) {
            ++grp_cnt;
            if (g_ge_image_base != 0 && vt >= g_ge_image_base) {
                last_vt = static_cast<std::uint64_t>(vt - g_ge_image_base);
            }
        }
        if (opt && vt == vt_cond_grp) {
            GameEngine_EmevdCondGroup_Eval(node, step_arg, ev);
        } else {
            reinterpret_cast<CondEvalFn>(vtbl[0])(node, step_arg, ev);
        }
    }

    if (sample) {
        g_s5_xray.emevd_events.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.emevd_groups.fetch_add(grp_cnt, std::memory_order_relaxed);
        if (last_vt != 0ULL) {
            g_s5_xray.emevd_hot_vt.store(last_vt, std::memory_order_relaxed);
        }
    }

    // Mode 2 optimization: `[mgr+0x18]` and `[mgr+0x1c]` are invariant during the
    // condition-bit reduction pass below, so check once before chasing the list.
    if (opt && (*reinterpret_cast<const std::int32_t*>(mgr + 0x18) <=
                *reinterpret_cast<const std::int32_t*>(mgr + 0x1c))) {
        return;
    }

    auto* ev_bytes = static_cast<std::uint8_t*>(ev);
    for (std::uint8_t* node = *reinterpret_cast<std::uint8_t**>(mgr + 0x08); node != nullptr;
         node = *reinterpret_cast<std::uint8_t**>(node + 0x20)) {
        if (!opt && (*reinterpret_cast<const std::int32_t*>(mgr + 0x18) <=
                     *reinterpret_cast<const std::int32_t*>(mgr + 0x1c))) {
            continue;
        }
        const std::int8_t gid = *reinterpret_cast<const std::int8_t*>(node + 0x08);
        if (gid == 0) {
            auto* c = *reinterpret_cast<std::uint8_t**>(node + 0x10);
            while (c != nullptr) {
                const std::uint8_t fl = c[0x18];
                if ((fl & 0x01u) != 0u) {
                    if ((fl & 0x02u) == 0u) break;
                } else if ((c[0x10] & 0x01u) == 0u) {
                    break;
                }
                c = *reinterpret_cast<std::uint8_t**>(c + 0x08);
            }
            continue;
        }

        const std::uint32_t bit_idx = static_cast<std::uint32_t>((gid > 0 ? gid : (16 - gid)) - 1);
        auto* mask_ptr = *reinterpret_cast<std::uint32_t**>(ev_bytes + 0x20);
        if (((*mask_ptr) & (1u << bit_idx)) != 0u) {
            continue;
        }

        auto* c = *reinterpret_cast<std::uint8_t**>(node + 0x10);
        bool satisfied = false;
        if (gid < 0) {
            if (!c) {
                satisfied = true;
            } else {
                for (; c != nullptr; c = *reinterpret_cast<std::uint8_t**>(c + 0x08)) {
                    const std::uint8_t fl = c[0x18];
                    if ((fl & 0x01u) != 0u) {
                        if ((fl & 0x02u) != 0u) {
                            satisfied = true;
                            break;
                        }
                    } else if ((c[0x10] & 0x01u) != 0u) {
                        satisfied = true;
                        break;
                    }
                }
            }
        } else {
            satisfied = true;
            for (; c != nullptr; c = *reinterpret_cast<std::uint8_t**>(c + 0x08)) {
                const std::uint8_t fl = c[0x18];
                if ((fl & 0x01u) != 0u) {
                    if ((fl & 0x02u) == 0u) {
                        satisfied = false;
                        break;
                    }
                } else if ((c[0x10] & 0x01u) == 0u) {
                    satisfied = false;
                    break;
                }
            }
        }

        if (satisfied) {
            *mask_ptr |= (1u << bit_idx);
        }
    }
}

namespace {

// Strictly single-tick, stack-scoped L1 lookup cache armed ONLY inside the
// read-only condition-evaluation pass of GameEngine_Emevd_Step (0x012f0f90)
// and cleared immediately on exit (or around any non-standard event vtable).
//
// Chalice-safe by construction:
//   - Zero cross-frame state (cannot leak Chalice Altar rebinds across frames
//     or altar switches).
//   - Caches only `(block_id -> block_base)` pointers for EventFlagMan, NEVER
//     the flag bit value itself, so even in-tick flag writes remain live.
struct EmevdTickCache {
    static constexpr std::uint32_t kEflagSlots = 32u;
    static constexpr std::uint32_t kChrSlots   = 64u;
    static constexpr std::uint32_t kRegSlots   = 32u;

    struct EflagSlot {
        std::uint32_t block_id = 0u;
        std::uint16_t gen      = 0u;
        const std::uint8_t* block_base = nullptr;
    };
    struct ChrSlot {
        std::int32_t  entity_id = -1;
        std::uint16_t gen       = 0u;
        void*         ptr       = nullptr;
    };
    struct RegSlot {
        std::int32_t  region_id = 0;
        std::uint16_t gen       = 0u;
        void*         ptr       = nullptr;
    };

    const std::uint8_t* eflag_mgr  = nullptr;
    const std::uint8_t* region_mgr = nullptr;
    const std::uint8_t* world_chr  = nullptr;
    std::uint16_t       gen        = 1u;
    EflagSlot           eflag[kEflagSlots]{};
    ChrSlot             chr[kChrSlots]{};
    RegSlot             reg[kRegSlots]{};

    void Invalidate() noexcept {
        ++gen;
        if (gen == 0u) {
            for (auto& s : eflag) s.gen = 0u;
            for (auto& s : chr)   s.gen = 0u;
            for (auto& s : reg)   s.gen = 0u;
            gen = 1u;
        }
        eflag_mgr  = nullptr;
        region_mgr = nullptr;
        world_chr  = nullptr;
    }
};

thread_local EmevdTickCache* tl_emevd_tick_cache = nullptr;

inline const std::uint8_t* EventFlagManLookupBlockBase(const std::uint8_t* mgr,
                                                       std::uint32_t block_id) noexcept {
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
    const auto* sentinel = load_ptr(mgr + 0x38);
    if (!sentinel) {
        return nullptr;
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
        return nullptr;
    }
    const std::uint32_t kind = load_u32(lb + 0x28);
    if (kind == 2u) {
        return load_ptr(lb + 0x30);
    }
    if (kind == 1u) {
        const std::uint32_t stride = load_u32(mgr + 0x20);
        const auto* flat_base      = load_ptr(mgr + 0x28);
        const std::uint32_t bidx   = load_u32(lb + 0x30);
        return flat_base + static_cast<std::uint64_t>(stride * bidx);
    }
    return nullptr;
}

inline void ApplyEmevdEdgeCond4(std::uint8_t* cond, std::uint8_t val) noexcept {
    const std::uint8_t mode = cond[0x28];
    switch (mode) {
    case 0u: {
        const std::uint8_t eq = (val == cond[0x29]) ? 1u : 0u;
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xfeu) | eq);
        break;
    }
    case 1u: {
        const std::uint8_t exp  = cond[0x29];
        const std::uint8_t prev = cond[0x2a];
        const std::uint8_t eq   = (exp != prev && val == exp) ? 1u : 0u;
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xfeu) | eq);
        cond[0x2a] = (exp == prev) ? val : prev;
        break;
    }
    case 2u: {
        const std::uint8_t exp  = cond[0x29];
        const std::uint8_t prev = cond[0x2a];
        const std::uint8_t eq   = (exp != prev && val == exp) ? 1u : 0u;
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xfeu) | eq);
        cond[0x2a] = val;
        break;
    }
    case 3u: {
        const std::uint8_t neq = (cond[0x2a] != val) ? 1u : 0u;
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xfeu) | neq);
        cond[0x2a] = val;
        break;
    }
    default:
        break;
    }
}

} // namespace

// ============================================================================
// [79] 0x012ebca0 (67 B) — EmevdCondGroup_Eval (vtable 0x531c970 +0x00)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCondGroup_Eval(void* grp_ptr, void* step_arg, void* ev) noexcept {
    auto* grp = static_cast<std::uint8_t*>(grp_ptr);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.lua_sample_active;
    const std::uintptr_t vt_eflag_cond  = ResolveVma(0x0532cbf0ULL);
    const std::uintptr_t vt_cgroup_cond = ResolveVma(0x0532ca70ULL);
    const std::uintptr_t vt_estate_cond = ResolveVma(0x0532c970ULL);
    const std::uintptr_t vt_cact_cond   = ResolveVma(0x0532c470ULL);
    const std::uintptr_t vt_dmgact_cond = ResolveVma(0x0536c460ULL);
    const std::uintptr_t vt_region_cond = ResolveVma(0x05387120ULL);
    const std::uintptr_t vt_dist_cond   = ResolveVma(0x0532cb70ULL);
    std::uint64_t cond_cnt = 0ULL;
    std::uint64_t hot_vt = 0ULL;
    using CondTickFn = void (PS4_SYSV_ABI*)(void*, void*, void*);
    for (auto* c = *reinterpret_cast<std::uint8_t**>(grp + 0x10); c != nullptr;
         c = *reinterpret_cast<std::uint8_t**>(c + 0x08)) {
        auto** cvtbl = *reinterpret_cast<void***>(c);
        const auto vt = reinterpret_cast<std::uintptr_t>(cvtbl);
        if (sample) {
            ++cond_cnt;
            if (g_ge_image_base != 0 && vt >= g_ge_image_base) {
                const std::uint64_t vt_off = static_cast<std::uint64_t>(vt - g_ge_image_base);
                hot_vt = vt_off;
                RecordEmevdCondVt(vt_off);
            }
        }
        if (opt) {
            if (vt == vt_cgroup_cond) {
                GameEngine_EmevdCond_CondGroup_Eval(c, step_arg, ev);
            } else if (vt == vt_eflag_cond) {
                GameEngine_EmevdCond_EventFlag_Eval(c, step_arg, ev);
            } else if (vt == vt_estate_cond) {
                GameEngine_EmevdCond_EntityState_Eval(c, step_arg, ev);
            } else if (vt == vt_dmgact_cond) {
                GameEngine_EmevdCond_DamageOrAct_Eval(c, step_arg, ev);
            } else if (vt == vt_region_cond) {
                GameEngine_EmevdCond_InsideRegion_Eval(c, step_arg, ev);
            } else if (vt == vt_dist_cond) {
                GameEngine_EmevdCond_EntityDist_Eval(c, step_arg, ev);
            } else if (vt == vt_cact_cond) {
                GameEngine_EmevdCond_ChrAction_Eval(c, step_arg, ev);
            } else {
                reinterpret_cast<CondTickFn>(cvtbl[0x10 / 8])(c, step_arg, ev);
            }
        } else {
            reinterpret_cast<CondTickFn>(cvtbl[0x10 / 8])(c, step_arg, ev);
        }
    }
    if (sample && cond_cnt != 0ULL) {
        g_s5_xray.emevd_conds.fetch_add(cond_cnt, std::memory_order_relaxed);
        if (hot_vt != 0ULL) {
            g_s5_xray.emevd_cond_hot_vt.store(hot_vt, std::memory_order_relaxed);
        }
    }
}

// ============================================================================
// [82] 0x01399bf0 (247 B) — EventFlagMan::GetFlag
//
// Exact 1:1 Dinkumware std::map Red-Black tree lookup + MSB bit test with
// exact Barrett multiply-shift for `divisor == 1000`.
// Never caches across calls/frames (Chalice Altar rebinds via erase+insert).
// In Mode 2, when called strictly inside the single-tick read-only condition
// loop of `GameEngine_Emevd_Step`, uses stack-scoped `tl_emevd_tick_cache`
// (`block_id -> block_base` pointer only; flag bit is always read live).
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_EventFlagMan_GetFlag(void* /*self_unused*/, std::int32_t flag_id) noexcept {
    if (BbCheats::ShouldSpoofEventFlag(flag_id)) [[unlikely]] {
        return 1u;
    }
    auto* mgr = *GuestPtr<std::uint8_t*>(0x0553b100ULL);
    if (!mgr) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b19aULL));
        mgr = *GuestPtr<std::uint8_t*>(0x0553b100ULL);
    }
    const bool sample = g_s5_xray.lua_sample_active;
    if (sample) [[unlikely]] {
        g_s5_xray.eflag_total.fetch_add(1ULL, std::memory_order_relaxed);
    }

    if (EmevdTickCache* tc = tl_emevd_tick_cache; tc != nullptr && mgr != nullptr && flag_id >= 0) [[likely]] {
        const std::uint32_t divisor = *reinterpret_cast<const std::uint32_t*>(mgr + 0x1c);
        if (divisor == 1000u) [[likely]] {
            if (tc->eflag_mgr != mgr) [[unlikely]] {
                tc->eflag_mgr = mgr;
                for (auto& s : tc->eflag) s.gen = 0u;
            }
            const std::uint32_t uflag = static_cast<std::uint32_t>(flag_id);
            const std::uint32_t block_id =
                static_cast<std::uint32_t>((static_cast<std::uint64_t>(uflag) * 0x10624dd3ULL) >> 38);
            const std::uint32_t rem = uflag - block_id * 1000u;
            auto& slot = tc->eflag[(block_id ^ (block_id >> 5)) & (EmevdTickCache::kEflagSlots - 1u)];
            const std::uint8_t* block_base = nullptr;
            if (slot.gen == tc->gen && slot.block_id == block_id) [[likely]] {
                if (sample) [[unlikely]] {
                    g_s5_xray.eflag_hits.fetch_add(1ULL, std::memory_order_relaxed);
                }
                block_base = slot.block_base;
            } else {
                block_base      = EventFlagManLookupBlockBase(mgr, block_id);
                slot.block_id   = block_id;
                slot.gen        = tc->gen;
                slot.block_base = block_base;
            }
            if (!block_base) {
                return 0u;
            }
            const std::uint8_t byte_val = block_base[rem >> 3];
            const std::uint32_t bit_idx = (~rem) & 7u;
            return static_cast<std::uint8_t>((byte_val >> bit_idx) & 1u);
        }
    }

    return EventFlagManLookupFlag(mgr, flag_id);
}

// ============================================================================
// [81] 0x017a7e00 (94 B) — EmevdCond_EventFlag_Eval (vtable 0x532cbf0 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_EventFlag_Eval(void* cond_ptr, void* /*step_arg*/, void* /*ev*/) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    const std::uint32_t expected = cond[0x28];
    const bool opt = NativeOptActive();
    void* flag_host = *GuestPtr<void*>(0x0553b0d8ULL);
    if (!opt && !flag_host) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b1c2ULL));
    }
    const std::int32_t flag_id = *reinterpret_cast<const std::int32_t*>(cond + 0x2c);
    const std::uint8_t val =
        opt ? GameEngine_EventFlagMan_GetFlag(flag_host, flag_id)
            : ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, std::int32_t)>(0x01399bf0ULL)(flag_host, flag_id);
    const std::uint8_t eq = (static_cast<std::uint32_t>(val) == expected) ? 1u : 0u;
    cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xfeu) | eq);
}

// ============================================================================
// [91] 0x012ec5a0 (191 B) — EmevdEvent_EvalCondGroupById
// ============================================================================
std::int32_t PS4_SYSV_ABI GameEngine_EmevdEvent_EvalCondGroupById(void* grp_list_hdr,
                                                                  std::int8_t group_id) noexcept {
    auto* hdr = static_cast<std::uint8_t*>(grp_list_hdr);
    auto* node = *reinterpret_cast<std::uint8_t**>(hdr);
    while (node != nullptr && static_cast<std::int8_t>(node[0x08]) != group_id) {
        node = *reinterpret_cast<std::uint8_t**>(node + 0x18);
    }

    std::int32_t res = 1;
    if (node != nullptr) {
        auto* c = *reinterpret_cast<const std::uint8_t* const*>(node + 0x10);
        if (group_id < 0) {
            if (c == nullptr) {
                return 1;
            }
            res = 0;
            while (c != nullptr) {
                const std::uint8_t f18 = c[0x18];
                const bool ok = ((f18 & 1u) == 0u) ? ((c[0x10] & 1u) != 0u) : ((f18 & 2u) != 0u);
                if (ok) {
                    res = 1;
                    break;
                }
                c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08);
            }
        } else {
            while (c != nullptr) {
                const std::uint8_t f18 = c[0x18];
                const bool ok = ((f18 & 1u) == 0u) ? ((c[0x10] & 1u) != 0u) : ((f18 & 2u) != 0u);
                if (!ok) {
                    res = 0;
                    break;
                }
                c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08);
            }
        }
    }

    if (group_id == 0) {
        const std::int32_t cur = *reinterpret_cast<const std::int32_t*>(hdr + 0x18);
        const std::int32_t lim = *reinterpret_cast<const std::int32_t*>(hdr + 0x1c);
        if (cur <= lim) {
            res = 2;
        }
    }
    return res;
}

// ============================================================================
// [92] 0x013c97a0 (395 B) — WorldChrMan_FindEntityById
// ============================================================================
void* PS4_SYSV_ABI GameEngine_WorldChrMan_FindEntityById(std::int32_t entity_id,
                                                         std::int32_t /*unused_esi*/,
                                                         std::int32_t* out_err) noexcept {
    auto** const world_slot = GuestPtr<std::uint8_t*>(0x0553e878ULL);
    std::uint8_t* world = *world_slot;
    if (world == nullptr || entity_id < 0) {
        if (out_err != nullptr) {
            *out_err = -1;
        }
        return nullptr;
    }

    const bool opt = NativeOptActive();
    if (opt && entity_id == 0x2710) [[likely]] {
        void* res = *reinterpret_cast<void**>(world + 0x60);
        if (res == nullptr && out_err != nullptr) {
            *out_err = -1;
        }
        return res;
    }

    EmevdTickCache* const tc = (opt && out_err == nullptr) ? tl_emevd_tick_cache : nullptr;
    EmevdTickCache::ChrSlot* chr_slot = nullptr;
    if (tc != nullptr) {
        if (tc->world_chr != world) [[unlikely]] {
            tc->world_chr = world;
            for (auto& s : tc->chr) s.gen = 0u;
        }
        const std::uint32_t uid = static_cast<std::uint32_t>(entity_id);
        chr_slot = &tc->chr[(uid ^ (uid >> 6)) & (EmevdTickCache::kChrSlots - 1u)];
        if (chr_slot->gen == tc->gen && chr_slot->entity_id == entity_id) [[likely]] {
            return chr_slot->ptr;
        }
    }

    const std::uint32_t rel = static_cast<std::uint32_t>(entity_id - 0x2710);
    if (rel >= 0x1000u) {
        std::int32_t h = -1;
        if (opt) {
            // Fast inline of 0x0191a440 sorted-bank binary search.
            const std::int32_t bank_cnt = *reinterpret_cast<const std::int32_t*>(world + 0x90);
            for (std::int32_t bi = 0; bi < bank_cnt; ++bi) {
                const auto* b = *reinterpret_cast<const std::uint8_t* const*>(
                    world + 0x98 + static_cast<std::size_t>(bi) * 8u);
                const std::int32_t n = *reinterpret_cast<const std::int32_t*>(b + 0xe0);
                if (n <= 0) {
                    continue;
                }
                const auto* pairs = *reinterpret_cast<const std::int32_t* const*>(b + 0xe8);
                std::int32_t lo = 0;
                std::int32_t hi = n - 1;
                while (lo <= hi) {
                    const std::int32_t mid = (lo + hi) >> 1;
                    const std::int32_t key = pairs[static_cast<std::size_t>(mid) * 2u];
                    if (key == entity_id) {
                        const std::int32_t val = pairs[static_cast<std::size_t>(mid) * 2u + 1u];
                        if (val >= 0) {
                            h = val;
                        }
                        break;
                    }
                    if (key < entity_id) {
                        lo = mid + 1;
                    } else {
                        hi = mid - 1;
                    }
                }
                if (h >= 0) {
                    break;
                }
            }
        } else {
            using LookupHandleFn = std::int32_t(PS4_SYSV_ABI*)(void*, std::int32_t);
            h = ResolveFn<LookupHandleFn>(0x0191a440ULL)(world, entity_id);
        }
        if (h >= 0) {
            const std::int32_t bank = (h >> 14) & 0x3F;
            const std::int32_t idx = h & 0x3FFF;
            void* found = nullptr;
            if (bank < *reinterpret_cast<const std::int32_t*>(world + 0x20)) {
                auto* banks = *reinterpret_cast<const std::uint8_t* const*>(world + 0x28);
                const std::uint8_t* b = banks + static_cast<std::size_t>(bank) * 0x160u;
                if (idx < *reinterpret_cast<const std::int32_t*>(b + 0xb8)) {
                    auto* arr = *reinterpret_cast<const std::uint8_t* const*>(b + 0xc0);
                    found = *reinterpret_cast<void* const*>(arr + static_cast<std::size_t>(idx) * 0x38u);
                }
            } else {
                auto* meta = *reinterpret_cast<const std::uint8_t* const*>(world + 0x08);
                if (bank == *reinterpret_cast<const std::int32_t*>(meta + 0x18) &&
                    idx < *reinterpret_cast<const std::int32_t*>(world + 0x30)) {
                    auto* arr = *reinterpret_cast<const std::uint8_t* const*>(world + 0x38);
                    found = *reinterpret_cast<void* const*>(arr + static_cast<std::size_t>(idx) * 0x38u);
                }
            }
            if (found != nullptr) {
                if (chr_slot != nullptr) {
                    chr_slot->entity_id = entity_id;
                    chr_slot->gen       = tc->gen;
                    chr_slot->ptr       = found;
                }
                return found;
            }
        }
    }

    void* res = nullptr;
    if (entity_id == 0x2710) {
        world = *world_slot;
        if (world == nullptr) {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                GuestPtr<void>(0x0493b369ULL), 0xb1,
                GuestPtr<void>(0x0493b3bdULL),
                GuestPtr<void>(0x0493b26bULL));
            world = *world_slot;
        }
        res = *reinterpret_cast<void**>(world + 0x60);
    }

    if (entity_id >= 0x2711) {
        world = *world_slot;
        if (world == nullptr) {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                GuestPtr<void>(0x0493b369ULL), 0xb1,
                GuestPtr<void>(0x0493b3bdULL),
                GuestPtr<void>(0x0493b26bULL));
            world = *world_slot;
        }
        const std::int32_t count = *reinterpret_cast<const std::int32_t*>(world + 0x30);
        res = nullptr;
        if (count > 0) {
            const std::int32_t target_idx = entity_id - 0x2711;
            auto* arr = *reinterpret_cast<const std::uint8_t* const*>(world + 0x38);
            for (std::int32_t i = 0; i < count; ++i) {
                auto* ent = *reinterpret_cast<std::uint8_t* const*>(arr + static_cast<std::size_t>(i) * 0x38u);
                if (ent != nullptr && *reinterpret_cast<const std::int32_t*>(ent + 0x3b8) == target_idx) {
                    res = ent;
                    break;
                }
            }
        }
    }

    if (chr_slot != nullptr) {
        chr_slot->entity_id = entity_id;
        chr_slot->gen       = tc->gen;
        chr_slot->ptr       = res;
    }
    if (res == nullptr && out_err != nullptr) {
        *out_err = -1;
    }
    return res;
}

// ============================================================================
// [93] 0x017a5320 (356 B) — EmevdCond_CondGroup_Eval (vtable 0x532ca70 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_CondGroup_Eval(void* cond_ptr, void* /*step_arg*/,
                                                      void* ev_ptr) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    auto* ev = static_cast<std::uint8_t*>(ev_ptr);
    const std::int32_t target_gid = *reinterpret_cast<const std::int32_t*>(cond + 0x2c);

    std::int32_t eval_res = 1;
    if (target_gid != 0) {
        eval_res = GameEngine_EmevdEvent_EvalCondGroupById(ev + 0x30, static_cast<std::int8_t>(target_gid));
    } else {
        auto* main_grp = *reinterpret_cast<const std::uint8_t* const*>(ev + 0x40);
        if (main_grp != nullptr) {
            auto* c = *reinterpret_cast<const std::uint8_t* const*>(main_grp + 0x10);
            if (static_cast<std::int8_t>(main_grp[0x08]) < 0) {
                if (c != nullptr) {
                    eval_res = 0;
                    while (c != nullptr) {
                        const std::uint8_t f18 = c[0x18];
                        const bool ok = ((f18 & 1u) == 0u) ? ((c[0x10] & 1u) != 0u) : ((f18 & 2u) != 0u);
                        if (ok) {
                            eval_res = 1;
                            break;
                        }
                        c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08);
                    }
                }
            } else {
                while (c != nullptr) {
                    const std::uint8_t f18 = c[0x18];
                    const bool ok = ((f18 & 1u) == 0u) ? ((c[0x10] & 1u) != 0u) : ((f18 & 2u) != 0u);
                    if (!ok) {
                        eval_res = 0;
                        break;
                    }
                    c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08);
                }
            }
        }
        const std::int32_t cur = *reinterpret_cast<const std::int32_t*>(ev + 0x48);
        const std::int32_t lim = *reinterpret_cast<const std::int32_t*>(ev + 0x4c);
        if (cur <= lim) {
            eval_res = 2;
        }
    }

    std::uint8_t cur_bit = (eval_res > 0) ? 1u : 0u;
    const std::uint32_t mode = cond[0x28];
    if (cond[0x2b] != 0u) {
        if (mode >= 1u && mode <= 3u) {
            cond[0x2a] = cur_bit;
        }
        cond[0x2b] = 0u;
    }

    switch (mode) {
    case 0u: {
        const std::uint8_t x = static_cast<std::uint8_t>(cur_bit ^ cond[0x29]);
        cond[0x10] = static_cast<std::uint8_t>(((cond[0x10] & 0xFEu) | x) ^ 1u);
        break;
    }
    case 1u: {
        const std::uint8_t exp = cond[0x29];
        const std::uint8_t prev = cond[0x2a];
        const std::uint8_t eq_cur = (exp == cur_bit) ? 1u : 0u;
        const std::uint8_t ne_prev = (exp != prev) ? 1u : 0u;
        const std::uint8_t next_prev = (exp != prev) ? prev : cur_bit;
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xFEu) | (eq_cur & ne_prev));
        cond[0x2a] = next_prev;
        break;
    }
    case 2u: {
        const std::uint8_t exp = cond[0x29];
        const std::uint8_t eq_cur = (exp == cur_bit) ? 1u : 0u;
        const std::uint8_t ne_prev = (exp != cond[0x2a]) ? 1u : 0u;
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xFEu) | (eq_cur & ne_prev));
        cond[0x2a] = cur_bit;
        break;
    }
    case 3u: {
        const std::uint8_t chg = static_cast<std::uint8_t>(cond[0x2a] ^ cur_bit);
        cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xFEu) | chg);
        cond[0x2a] = cur_bit;
        break;
    }
    default:
        break;
    }
}

// ============================================================================
// [94] 0x017a3be0 (112 B) — EmevdCond_EntityState_Eval (vtable 0x532c970 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_EntityState_Eval(void* cond_ptr, void* /*step_arg*/,
                                                        void* /*ev*/) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    const bool opt = NativeOptActive();
    if (!opt && *GuestPtr<void*>(0x0553b0c8ULL) == nullptr) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b1d1ULL));
    }
    const std::int32_t entity_id = *reinterpret_cast<const std::int32_t*>(cond + 0x28);
    const std::int32_t expected = static_cast<std::int32_t>(*reinterpret_cast<const std::int8_t*>(cond + 0x2c));
    auto* ent = static_cast<const std::uint8_t*>(
        GameEngine_WorldChrMan_FindEntityById(entity_id, 0, nullptr));
    const std::uint8_t eq =
        (ent != nullptr && *reinterpret_cast<const std::int32_t*>(ent + 0x78) == expected) ? 1u : 0u;
    cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xFEu) | eq);
}

// ============================================================================
// [95] 0x0179c840 (232 B) — EmevdCond_ChrAction_Eval (vtable 0x532c470 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_ChrAction_Eval(void* cond_ptr, void* /*step_arg*/,
                                                      void* /*ev*/) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    const std::int32_t entity_id = *reinterpret_cast<const std::int32_t*>(cond + 0x2c);
    auto* ent = static_cast<std::uint8_t*>(
        GameEngine_WorldChrMan_FindEntityById(entity_id, 0, nullptr));
    if (ent == nullptr) {
        return;
    }
    using GetSubObjFn = std::uint8_t*(PS4_SYSV_ABI*)(void*);
    auto* ent_vtbl = *reinterpret_cast<void** const*>(ent);
    std::uint8_t* sub = reinterpret_cast<GetSubObjFn>(ent_vtbl[0x160 / 8])(ent);

    std::uint8_t b0 = 0u, b1 = 0u, b2 = 0u, b3 = 0u;
    if (sub != nullptr) {
        auto* pB0 = *reinterpret_cast<const std::uint8_t* const*>(sub + 0xb0);
        if (pB0 != nullptr) {
            auto* p560 = *reinterpret_cast<const std::uint8_t* const*>(pB0 + 0x560);
            const std::uint32_t st = *reinterpret_cast<const std::uint32_t*>(p560 + 0xc4);
            b2 = (st == 1u) ? 1u : 0u;
            b3 = (st == 3u) ? 1u : 0u;
            b1 = (st == 2u) ? 1u : 0u;
            b0 = (st != 1u && st != 2u && st != 3u) ? 1u : 0u;
        }
    }

    std::uint8_t bit = 0u;
    switch (cond[0x28]) {
    case 0u: bit = b0; break;
    case 1u: bit = b1; break;
    case 2u: bit = b2; break;
    case 3u: bit = b3; break;
    default: return;
    }
    cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xFEu) | bit);
}

// ============================================================================
// [80] 0x0041cba0 (61 B) — hkHardwareInfo::create
//
// Mode 1: exact 1:1 PS4 parity (`m_numThreads = 6` -> 5 Havok workers + main).
// Mode 2: applies `BB_HAVOK_EXTRA_WORKERS` (`0..2`), dynamically scaling
// `hkHardwareInfo->m_numThreads` up to `8` (`7` workers + main = 8 threads,
// exact static capacity of `hkpMultithreadedSimulation`'s embedded 8-slot
// `0x3c0`-stride per-thread array `[+0x10 .. +0x1e10)` before `[+0x1e20]`).
// ============================================================================
void* PS4_SYSV_ABI GameEngine_HkHardwareInfo_Create() noexcept {
    auto** tm_slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsHkThreadMemGot);
    std::uint8_t* tm = *tm_slot;
    void* heap = *reinterpret_cast<void**>(tm + 0x58);
    auto** hv = *reinterpret_cast<void***>(heap);
    auto* info = static_cast<std::uint8_t*>(
        reinterpret_cast<void* (PS4_SYSV_ABI*)(void*, std::int32_t)>(hv[0x10 / 8])(heap, 0x18));
    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0041cbe0ULL)(info);

    if (NativeOptActive() && info != nullptr) {
        int extra = 0;
        if (const char* env = std::getenv("BB_HAVOK_EXTRA_WORKERS"); env && env[0] != '\0') {
            extra = std::atoi(env);
        }
        // Keep default `extra = 0` (`w=5` workers + main = 6 threads, all on CCD0 sharing
        // one L3 cache with `MOMainThread`). Scaling to `w=7` overflows onto CCD1 and
        // regressed `HavokWorldUpdate_Pre` + `FootIk` + `CPU 1 Work` due to cross-CCD L3
        // cache-line bouncing on dual-CCD CPUs.
        if (extra > 0) {
            if (extra > 2) extra = 2;
            const std::int32_t base_threads = *reinterpret_cast<const std::int32_t*>(info + 0x0c);
            std::int32_t scaled = base_threads + extra;
            if (scaled > 8) scaled = 8;
            *reinterpret_cast<std::int32_t*>(info + 0x0c) = scaled;
            std::fprintf(stderr,
                         "[GameEngine] Havok hkHardwareInfo::m_numThreads scaled: %d -> %d "
                         "(w=%d workers + main, BB_HAVOK_EXTRA_WORKERS=%d)\n",
                         base_threads, scaled, scaled - 1, extra);
        }
    }
    return info;
}

// ============================================================================
// [64] 0x00991dd0 (316 B) — hkbRagdollSceneModifier::modify
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbSceneMod_Ragdoll(void* mod_ptr, void* char_map, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(mod_ptr);
    auto* ctx  = static_cast<std::uint8_t*>(char_map);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.hkb_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    if (!opt) {
        HkMonitorPush16(kVmaStrSmRagdoll);
    }

    if (*reinterpret_cast<void**>(self + 0x10) != nullptr) {
        auto fn_drive = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, float)>(0x0098b540ULL);
        auto fn_get   = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x0098d020ULL);

        std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        for (std::int32_t i = 0; i < n; ++i) {
            auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
            std::uint8_t* entry = arr[i];
            std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
            if (void* rag = *reinterpret_cast<void**>(ch + 0x40)) {
                fn_drive(rag, *reinterpret_cast<void**>(entry + 0x10),
                         *reinterpret_cast<void**>(entry + 0x08), dt);
                n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
            }
        }

        if (ctx[0x20] == 0u && dt > 0.0f) {
            void* phys = *reinterpret_cast<void**>(self + 0x10);
            auto* pvtbl = *reinterpret_cast<void***>(phys);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, float)>(pvtbl[0x68 / 8])(phys, dt);
            n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        }

        for (std::int32_t i = 0; i < n; ++i) {
            auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
            std::uint8_t* entry = arr[i];
            std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
            if (void* rag = *reinterpret_cast<void**>(ch + 0x40)) {
                fn_get(rag, *reinterpret_cast<void**>(entry + 0x10),
                       *reinterpret_cast<void**>(entry + 0x08));
                n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
            }
        }
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrSmEnd);
    }
    if (sample) {
        g_s5_xray.hkb_sm_rag_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [65] 0x00991f40 (403 B) — hkbCharacterControllerSceneModifier::modify
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbSceneMod_CharCtrl(void* mod_ptr, void* char_map, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(mod_ptr);
    auto* ctx  = static_cast<std::uint8_t*>(char_map);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.hkb_sample_active;

    if (!opt) {
        HkMonitorPush16(kVmaStrSmCharCtrl);
    }

    if (*reinterpret_cast<void**>(self + 0x10) != nullptr && dt > 0.0f) {
        const std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        std::uint8_t any_active = 0u;
        std::uint64_t cc_cnt = 0ULL;

        using CcPreFn    = void (PS4_SYSV_ABI*)(void*, void*, void*, float);
        using CcActiveFn = std::uint8_t (PS4_SYSV_ABI*)(void*);
        using CcPostFn   = void (PS4_SYSV_ABI*)(void*, void*, void*, float);

        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        if (n > 0) {
            for (std::int32_t i = 0; i < n; ++i) {
                auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
                std::uint8_t* entry = arr[i];
                std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
                if (void* cc = *reinterpret_cast<void**>(ch + 0x50)) {
                    auto* cvtbl = *reinterpret_cast<void***>(cc);
                    if (sample) {
                        ++cc_cnt;
                        if (g_s5_xray.hkb_sm_cc_vt.load(std::memory_order_relaxed) == 0ULL &&
                            g_ge_image_base != 0) {
                            const auto vt = reinterpret_cast<std::uintptr_t>(cvtbl);
                            if (vt >= g_ge_image_base) {
                                g_s5_xray.hkb_sm_cc_vt.store(vt - g_ge_image_base,
                                                             std::memory_order_relaxed);
                            }
                        }
                    }
                    const float ch_dt = (ch[0xdc] != 0u)
                                            ? *reinterpret_cast<const float*>(ch + 0xd8)
                                            : dt;
                    reinterpret_cast<CcPreFn>(cvtbl[0x38 / 8])(
                        cc, *reinterpret_cast<void**>(entry + 0x10),
                        *reinterpret_cast<void**>(entry + 0x08), ch_dt);
                    cvtbl = *reinterpret_cast<void***>(cc);
                    any_active = static_cast<std::uint8_t>(
                        (any_active & 1u) | reinterpret_cast<CcActiveFn>(cvtbl[0x48 / 8])(cc));
                }
            }
        }
        const std::uint64_t t1 = sample ? NowNs() : 0ULL;

        if ((any_active & 1u) != 0u || self[0x18] == 0u) {
            void* phys = *reinterpret_cast<void**>(self + 0x10);
            auto* pvtbl = *reinterpret_cast<void***>(phys);
            if (sample && g_s5_xray.hkb_sm_phys_vt.load(std::memory_order_relaxed) == 0ULL &&
                g_ge_image_base != 0) {
                const auto vt = reinterpret_cast<std::uintptr_t>(pvtbl);
                if (vt >= g_ge_image_base) {
                    g_s5_xray.hkb_sm_phys_vt.store(vt - g_ge_image_base,
                                                   std::memory_order_relaxed);
                }
            }
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, float)>(pvtbl[0x68 / 8])(phys, dt);
            ctx[0x20] = 1u;
        }
        const std::uint64_t t2 = sample ? NowNs() : 0ULL;

        if (n > 0) {
            for (std::int32_t i = 0; i < n; ++i) {
                auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
                std::uint8_t* entry = arr[i];
                std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
                if (void* cc = *reinterpret_cast<void**>(ch + 0x50)) {
                    auto* cvtbl = *reinterpret_cast<void***>(cc);
                    reinterpret_cast<CcPostFn>(cvtbl[0x40 / 8])(
                        cc, *reinterpret_cast<void**>(entry + 0x10),
                        *reinterpret_cast<void**>(entry + 0x08), dt);
                }
            }
        }
        const std::uint64_t t3 = sample ? NowNs() : 0ULL;

        if (sample) {
            g_s5_xray.hkb_sm_cc_l1_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
            g_s5_xray.hkb_sm_cc_ph_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
            g_s5_xray.hkb_sm_cc_l2_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
            g_s5_xray.hkb_sm_cc_cnt.fetch_add(cc_cnt, std::memory_order_relaxed);
        }
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrSmEnd);
    }
}

// ============================================================================
// [66] 0x009920e0 (201 B) — hkbFootIkSceneModifier::modify
//
// Audited 100% read-only thread-safe (`0x00953f90` + all callees use only
// per-character foot/pose state, read-only `hkpWorld::castRay`, TLS
// `hkLifoAllocator` / `hkMonitorStream`, and thread-safe `hkMemoryRouter::heap`).
// Mode 2 runs all active characters (`n >= 4`) in parallel across our already-hot
// `FastPoolSync` `HavokWorkerThread`s + `MOMainThread` via atomic work-stealing.
// ============================================================================
namespace {

using FootIkDoFn = void (PS4_SYSV_ABI*)(void*, void*, void*, float, float);

struct FootIkWorkItem {
    void* foot;
    void* info_ptr;
    void* pose_ptr;
    float scale;
};

struct FootIkParCtx {
    const FootIkWorkItem* items;
    std::int32_t count;
    float dt;
    FootIkDoFn fn;
    alignas(64) std::atomic<std::int32_t> next_idx{0};
};

void PS4_SYSV_ABI FootIkParWorker(void* arg) noexcept {
    auto* p = static_cast<FootIkParCtx*>(arg);
    const std::int32_t n = p->count;
    const FootIkDoFn fn = p->fn;
    const float dt = p->dt;
    for (;;) {
        const std::int32_t idx = p->next_idx.fetch_add(1, std::memory_order_relaxed);
        if (idx >= n) {
            break;
        }
        const FootIkWorkItem& it = p->items[idx];
        fn(it.foot, it.info_ptr, it.pose_ptr, dt, it.scale);
    }
}

} // namespace

void PS4_SYSV_ABI GameEngine_HkbSceneMod_FootIk(void* /*mod_ptr*/, void* char_map, float dt) noexcept {
    auto* ctx = static_cast<std::uint8_t*>(char_map);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.hkb_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    std::uint64_t cnt = 0ULL;

    if (!opt) {
        HkMonitorPush16(kVmaStrSmFootIk);
    }

    auto fn_foot_ik = ResolveFn<FootIkDoFn>(0x00953f90ULL);
    std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);

    std::uint8_t* pool = opt ? g_active_hkb_pool : nullptr;
    FastPoolSync* sync = (pool && pool[0x341] == 0u) ? FindPoolSyncFast(pool) : nullptr;
    const bool can_parallel =
        opt && sync && sync->use_fast && n >= 4 &&
        (*reinterpret_cast<const std::int32_t*>(pool + 0x338) > 0);

    if (can_parallel) {
        constexpr std::int32_t kMaxParItems = 128;
        FootIkWorkItem items[kMaxParItems];
        std::int32_t par_cnt = 0;
        auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
        std::int32_t overflow_start = n;

        for (std::int32_t i = 0; i < n; ++i) {
            std::uint8_t* entry = arr[i];
            std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
            if (void* foot = *reinterpret_cast<void**>(ch + 0x58)) {
                const auto* p_a0 = *reinterpret_cast<const std::uint8_t* const*>(ch + 0xa0);
                const float scale = p_a0 ? *reinterpret_cast<const float*>(p_a0 + 0x128) : -1.0f;
                if (par_cnt < kMaxParItems) {
                    items[par_cnt++] = {foot, *reinterpret_cast<void**>(entry + 0x10),
                                        *reinterpret_cast<void**>(entry + 0x08), scale};
                } else {
                    overflow_start = i;
                    break;
                }
            }
        }
        cnt = static_cast<std::uint64_t>(par_cnt);

        if (par_cnt >= 4) {
            FootIkParCtx par{items, par_cnt, dt, fn_foot_ik, {0}};
            void* saved_fn  = *reinterpret_cast<void**>(pool + 0x310);
            void* saved_arg = *reinterpret_cast<void**>(pool + 0x318);
            DispatchWorkers(pool, reinterpret_cast<void*>(&FootIkParWorker), &par);
            FootIkParWorker(&par);
            WaitForWorkersCompletion(pool);
            *reinterpret_cast<void**>(pool + 0x310) = saved_fn;
            *reinterpret_cast<void**>(pool + 0x318) = saved_arg;
        } else {
            for (std::int32_t i = 0; i < par_cnt; ++i) {
                const FootIkWorkItem& it = items[i];
                fn_foot_ik(it.foot, it.info_ptr, it.pose_ptr, dt, it.scale);
            }
        }

        // Tail fallback if > 128 active FootIk characters ever exist simultaneously.
        for (std::int32_t i = overflow_start; i < n; ++i) {
            std::uint8_t* entry = arr[i];
            std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
            if (void* foot = *reinterpret_cast<void**>(ch + 0x58)) {
                const auto* p_a0 = *reinterpret_cast<const std::uint8_t* const*>(ch + 0xa0);
                const float scale = p_a0 ? *reinterpret_cast<const float*>(p_a0 + 0x128) : -1.0f;
                fn_foot_ik(foot, *reinterpret_cast<void**>(entry + 0x10),
                           *reinterpret_cast<void**>(entry + 0x08), dt, scale);
                ++cnt;
            }
        }
    } else {
        for (std::int32_t i = 0; i < n; ++i) {
            auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
            std::uint8_t* entry = arr[i];
            std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
            if (void* foot = *reinterpret_cast<void**>(ch + 0x58)) {
                const auto* p_a0 = *reinterpret_cast<const std::uint8_t* const*>(ch + 0xa0);
                const float scale = p_a0 ? *reinterpret_cast<const float*>(p_a0 + 0x128) : -1.0f;
                fn_foot_ik(foot, *reinterpret_cast<void**>(entry + 0x10),
                           *reinterpret_cast<void**>(entry + 0x08), dt, scale);
                ++cnt;
                n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
            }
        }
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrSmEnd);
    }
    if (sample) {
        g_s5_xray.hkb_sm_foot_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        g_s5_xray.hkb_sm_foot_cnt.fetch_add(cnt, std::memory_order_relaxed);
    }
}

// ============================================================================
// [67] 0x009921b0 (179 B) — hkbHandIkSceneModifier::modify
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbSceneMod_HandIk(void* /*mod_ptr*/, void* char_map, float dt) noexcept {
    auto* ctx = static_cast<std::uint8_t*>(char_map);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.hkb_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    if (!opt) {
        HkMonitorPush16(kVmaStrSmHandIk);
    }

    auto fn_hand = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*, int, float)>(0x009a61a0ULL);
    std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
    for (std::int32_t i = 0; i < n; ++i) {
        auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
        std::uint8_t* entry = arr[i];
        std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
        if (void* hand = *reinterpret_cast<void**>(ch + 0x60)) {
            fn_hand(hand, *reinterpret_cast<void**>(entry + 0x10),
                    *reinterpret_cast<void**>(entry + 0x08), ctx, 0, dt);
            n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        }
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrSmEnd);
    }
    if (sample) {
        g_s5_xray.hkb_sm_hand_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [68] 0x00992270 (182 B) — hkbHandIkFixupSceneModifier::modify
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbSceneMod_HandIkFixup(void* /*mod_ptr*/, void* char_map, float dt) noexcept {
    auto* ctx = static_cast<std::uint8_t*>(char_map);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.hkb_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    if (!opt) {
        HkMonitorPush16(kVmaStrSmHandIkFixup);
    }

    auto fn_hand = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*, int, float)>(0x009a61a0ULL);
    std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
    for (std::int32_t i = 0; i < n; ++i) {
        auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
        std::uint8_t* entry = arr[i];
        std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
        if (void* hand = *reinterpret_cast<void**>(ch + 0x60)) {
            fn_hand(hand, *reinterpret_cast<void**>(entry + 0x10),
                    *reinterpret_cast<void**>(entry + 0x08), ctx, 1, dt);
            n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        }
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrSmEnd);
    }
    if (sample) {
        g_s5_xray.hkb_sm_hand_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [69] 0x00992330 (168 B) — hkbDockingSceneModifier::modify
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkbSceneMod_Docking(void* /*mod_ptr*/, void* char_map, float /*dt*/) noexcept {
    auto* ctx = static_cast<std::uint8_t*>(char_map);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.hkb_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    if (!opt) {
        HkMonitorPush16(kVmaStrSmDocking);
    }

    auto fn_dock = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x009bd440ULL);
    std::int32_t n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
    for (std::int32_t i = 0; i < n; ++i) {
        auto** arr = *reinterpret_cast<std::uint8_t***>(ctx + 0x10);
        std::uint8_t* entry = arr[i];
        std::uint8_t* ch    = *reinterpret_cast<std::uint8_t**>(entry + 0x00);
        if (void* dock = *reinterpret_cast<void**>(ch + 0x68)) {
            fn_dock(dock, *reinterpret_cast<void**>(entry + 0x10),
                    *reinterpret_cast<void**>(entry + 0x08));
            n = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
        }
    }

    if (!opt) {
        HkMonitorPush16(kVmaStrSmEnd);
    }
    if (sample) {
        g_s5_xray.hkb_sm_dock_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [70] 0x0207e780 (366 B) — DLBinaryEvent::Set (vtable 0x52b97a0)
// ============================================================================
std::int32_t PS4_SYSV_ABI GameEngine_DLBinaryEvent_Set(void* ev_ptr, std::uint8_t value) noexcept {
    auto* self = static_cast<std::uint8_t*>(ev_ptr);
    using LogErr3Fn = void (PS4_SYSV_ABI*)(const void*, int, const void*);
    auto* flags_atomic = reinterpret_cast<std::atomic<std::uint32_t>*>(self + 0x18);

    if ((flags_atomic->load(std::memory_order_relaxed) & 1u) == 0u) {
        ResolveFn<LogErr3Fn>(0x020b55b0ULL)(GuestPtr<void>(kVmaStrDlEvFile), 0x87,
                                            GuestPtr<void>(kVmaStrDlEvInitMsg));
    }

    void* mtx = self + 0x08;
    DlEvLockMutex(mtx);

    const std::uint32_t old_flags = flags_atomic->load(std::memory_order_relaxed);
    std::uint32_t new_flags =
        (old_flags & 0xfffffffdu) | (static_cast<std::uint32_t>(value) << 1);
    flags_atomic->store(new_flags, std::memory_order_release);

    if ((old_flags & 4u) != 0u && value == 1u) {
        const int cerr = ResolveFn<int (PS4_SYSV_ABI*)(void*)>(0x02bbe848ULL)(self + 0x10);
        if (cerr == 0x16) {
            ResolveFn<LogErr3Fn>(0x020b55b0ULL)(GuestPtr<void>(kVmaStrDlCondFile), 0x6a,
                                                GuestPtr<void>(kVmaStrDlCondInval));
        }
        new_flags &= ~4u;
        flags_atomic->store(new_flags, std::memory_order_release);
    }

    DlEvUnlockMutex(mtx);
    return 0;
}

// ============================================================================
// [71] 0x0207e8f0 (329 B) — DLBinaryEvent::Wait (vtable 0x52b97a0 +0x18)
//
// Mode 2 adaptive spin before mutex/cond_wait:
//   - Spins lock-free on `flags & 2` (150 us on MOMainThread, 25 us on workers),
//     eliminating kernel `pthread_cond_wait` + `pthread_cond_broadcast` syscalls
//     and 15-25 us OS wake-up latency on WorldChrMan C_Wait1/C_Wait3, MenuMan,
//     DrawEnd, and CSChrThread workers.
//   - Always completes the fast lock/recheck/unlock handshake afterward so even
//     stack-allocated events can NEVER suffer a UAF race with `Set()`'s unlock.
// ============================================================================
std::int32_t PS4_SYSV_ABI GameEngine_DLBinaryEvent_Wait(void* ev_ptr, std::uint32_t timeout_ms) noexcept {
    auto* self = static_cast<std::uint8_t*>(ev_ptr);
    using LogErr3Fn = void (PS4_SYSV_ABI*)(const void*, int, const void*);
    auto* flags_atomic = reinterpret_cast<std::atomic<std::uint32_t>*>(self + 0x18);

    if ((flags_atomic->load(std::memory_order_relaxed) & 1u) == 0u) {
        ResolveFn<LogErr3Fn>(0x020b55b0ULL)(GuestPtr<void>(kVmaStrDlEvFile), 0xa7,
                                            GuestPtr<void>(kVmaStrDlEvInitMsg));
    }

    const bool opt = NativeOptActive();
    const bool deep = DeepXRayEnabled();
    const std::uint64_t main_tid = g_main_thread_id_bits.load(std::memory_order_relaxed);
    const bool is_main = (main_tid != 0ULL) && (CurrentThreadIdBits() == main_tid);
    const std::uint64_t t_wait0 = (deep && is_main) ? NowNs() : 0ULL;

    bool resolved_spin = false;

    if (opt && timeout_ms == 0xffffffffu) {
        const std::uint64_t budget_ns = is_main ? DlEvMainSpinNs() : DlEvWorkerSpinNs();
        if (budget_ns > 0ULL && (flags_atomic->load(std::memory_order_acquire) & 2u) == 0u) {
            const std::uint32_t max_iters = is_main ? 16000u : 2500u;
            const std::uint64_t t_spin0 = (t_wait0 != 0ULL) ? t_wait0 : NowNs();
            for (std::uint32_t sp = 0u; sp < max_iters; ++sp) {
                if ((flags_atomic->load(std::memory_order_acquire) & 2u) != 0u) {
                    resolved_spin = true;
                    break;
                }
                _mm_pause();
                if ((sp & 63u) == 63u && t_spin0 != 0ULL && (NowNs() - t_spin0) >= budget_ns) {
                    break;
                }
            }
        }
    }

    void* mtx = self + 0x08;
    DlEvLockMutex(mtx);

    std::int32_t ret = 0;
    bool used_cond = false;
    while ((flags_atomic->load(std::memory_order_acquire) & 2u) == 0u) {
        used_cond = true;
        const std::uint32_t cur_flags = flags_atomic->load(std::memory_order_relaxed);
        flags_atomic->store(cur_flags | 4u, std::memory_order_relaxed);
        ret = ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t)>(0x02083e80ULL)(
            self + 0x10, mtx, timeout_ms);
        if (timeout_ms != 0xffffffffu || ret != 0) {
            break;
        }
    }

    DlEvUnlockMutex(mtx);

    if (deep) {
        if (is_main) {
            const std::uint64_t dt_ns = NowNs() - t_wait0;
            g_s5_xray.dlev_main_waits.fetch_add(1ULL, std::memory_order_relaxed);
            if (used_cond) {
                g_s5_xray.dlev_main_cond.fetch_add(1ULL, std::memory_order_relaxed);
            } else if (resolved_spin) {
                g_s5_xray.dlev_main_spin.fetch_add(1ULL, std::memory_order_relaxed);
            } else {
                g_s5_xray.dlev_main_fast.fetch_add(1ULL, std::memory_order_relaxed);
            }
            g_s5_xray.dlev_main_ns.fetch_add(dt_ns, std::memory_order_relaxed);
            if ((resolved_spin || used_cond) && g_ge_image_base != 0) {
                const auto ret_addr = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
                if (ret_addr >= g_ge_image_base && ret_addr < g_ge_image_base + 0x6000000ULL) {
                    RecordDlEvMainCaller(static_cast<std::uint64_t>(ret_addr - g_ge_image_base),
                                         dt_ns);
                }
            }
        } else if (opt && timeout_ms == 0xffffffffu) {
            if (used_cond) {
                g_s5_xray.dlev_wrk_cond.fetch_add(1ULL, std::memory_order_relaxed);
            } else if (resolved_spin) {
                g_s5_xray.dlev_wrk_spin.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }
    }

    return ret;
}

// ============================================================================
// Per-pool lockless 1,024-node free-list stand-in allocator for CSEzWork
// (`0x02032370`). Eliminates general-allocator heap lock contention while
// holding the pool queue lock (`pool + 0x30`). All alloc/free on a pool's job
// list runs under that pool's queue lock or in `~CSEzWork`, so zero extra locks
// are needed. Returns every cached node to the original allocator when the
// sentinel is freed in `~CSEzWork`.
// ============================================================================
namespace {

constexpr std::uintptr_t kVmaEzGeneralAllocator = 0x05540420ULL;
constexpr std::uintptr_t kVmaEzAllocatorVtable  = 0x053aefa0ULL;
constexpr int kEzAllocVtableSlots = 28;
constexpr std::size_t kEzAllocSlotIdx = 0x58u / 8u;
constexpr std::size_t kEzFreeSlotIdx  = 0x70u / 8u;
constexpr std::uint64_t kEzNodeSize   = 0x18ULL;
constexpr std::uint32_t kEzNodeCap    = 1024u;
constexpr std::size_t kEzMaxCaches    = 32u;

struct alignas(64) EzNodeCache {
    std::uint64_t vtable;
    std::uint64_t heap;
    std::uint64_t original;
    std::uint64_t sentinel;
    std::uint64_t top;
    std::uint32_t count;
    std::atomic<std::uint32_t> state; // 0 = free, 1 = claimed, 2 = in-use
    std::uint64_t slots[kEzAllocVtableSlots];
};

EzNodeCache g_ez_node_caches[kEzMaxCaches]{};

bool EzNodeCacheEnabled() noexcept {
    static const bool enabled = [] {
        const char* e = std::getenv("BB_EZ_NODE_CACHE");
        return !(e && e[0] == '0');
    }();
    return enabled;
}

using EzAllocAlignedFn = std::uint64_t (PS4_SYSV_ABI*)(std::uint64_t self, std::uint64_t size,
                                                       std::uint64_t align);
using EzFreeAlignedFn  = std::uint64_t (PS4_SYSV_ABI*)(std::uint64_t self, std::uint64_t p);

std::uint64_t PS4_SYSV_ABI EzNodeCache_Alloc(std::uint64_t self, std::uint64_t size,
                                             std::uint64_t align) noexcept {
    auto& c = *reinterpret_cast<EzNodeCache*>(static_cast<std::uintptr_t>(self));
    if (size == kEzNodeSize && align <= 8ULL && c.top != 0ULL) {
        const std::uint64_t node = c.top;
        c.top = *reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(node));
        --c.count;
        return node;
    }
    auto** orig_vtbl = *reinterpret_cast<void***>(static_cast<std::uintptr_t>(c.original));
    return reinterpret_cast<EzAllocAlignedFn>(orig_vtbl[kEzAllocSlotIdx])(c.original, size, align);
}

std::uint64_t PS4_SYSV_ABI EzNodeCache_Free(std::uint64_t self, std::uint64_t p) noexcept {
    auto& c = *reinterpret_cast<EzNodeCache*>(static_cast<std::uintptr_t>(self));
    const std::uint64_t original = c.original;
    auto** orig_vtbl = *reinterpret_cast<void***>(static_cast<std::uintptr_t>(original));
    auto fn_free = reinterpret_cast<EzFreeAlignedFn>(orig_vtbl[kEzFreeSlotIdx]);
    if (p != 0ULL && p == c.sentinel) {
        // ~CSEzWork's final free of the list sentinel: return every cached node first.
        for (std::uint32_t n = c.count < kEzNodeCap ? c.count : kEzNodeCap; n != 0u && c.top != 0ULL;
             --n) {
            const std::uint64_t node = c.top;
            c.top = *reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(node));
            fn_free(original, node);
        }
        c.top = 0ULL;
        c.count = 0u;
        c.sentinel = 0ULL;
        c.state.store(0u, std::memory_order_release);
        return fn_free(original, p);
    }
    if (p != 0ULL && c.count < kEzNodeCap) {
        *reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(p)) = c.top;
        c.top = p;
        ++c.count;
        return 0ULL;
    }
    return fn_free(original, p);
}

void MaybeInstallEzNodeCache(std::uint8_t* pool) noexcept {
    if (!EzNodeCacheEnabled() || !NativeOptActive()) {
        return;
    }
    const std::uint64_t general = *GuestPtr<const std::uint64_t>(kVmaEzGeneralAllocator);
    const std::uint64_t slot = *reinterpret_cast<const std::uint64_t*>(pool + 0x28);
    if (general == 0ULL || slot != general) {
        return;
    }
    const std::uint64_t vt = *reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(slot));
    if (vt != static_cast<std::uint64_t>(ResolveVma(kVmaEzAllocatorVtable))) {
        return;
    }
    for (EzNodeCache& c : g_ez_node_caches) {
        std::uint32_t expect = 0u;
        if (!c.state.compare_exchange_strong(expect, 1u, std::memory_order_acquire)) {
            continue;
        }
        const auto* src_vtbl = reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(vt));
        for (int i = 0; i < kEzAllocVtableSlots; ++i) {
            c.slots[i] = src_vtbl[i];
        }
        c.slots[kEzAllocSlotIdx] = reinterpret_cast<std::uint64_t>(&EzNodeCache_Alloc);
        c.slots[kEzFreeSlotIdx]  = reinterpret_cast<std::uint64_t>(&EzNodeCache_Free);
        c.vtable   = reinterpret_cast<std::uint64_t>(&c.slots[0]);
        c.heap     = *reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(slot + 8ULL));
        c.original = slot;
        c.sentinel = *reinterpret_cast<const std::uint64_t*>(pool + 0x18);
        c.top      = 0ULL;
        c.count    = 0u;
        c.state.store(2u, std::memory_order_release);
        *reinterpret_cast<std::uint64_t*>(pool + 0x28) = reinterpret_cast<std::uint64_t>(&c);
        return;
    }
}

} // namespace

// ============================================================================
// [74] 0x02032370 (450 B) — DLTaskWorkerPool::PopAndExecuteOneTask
//
// Pops one task from `[pool + 0x18]` under `[pool + 0x30]` mutex, runs
// `task->vtbl[0x10/8](task)`, decrements `[completion + 0x30]` and signals
// `DLBinaryEvent` when the last task finishes, unrefs `completion`, and
// disposes/queues the task per `[task + 0x10]` (`0=free`, `1=finishedQ`, `2=keep`).
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(void* pool_ptr) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    using LockFn      = void (PS4_SYSV_ABI*)(void*, std::uint32_t);
    using UnlockFn    = void (PS4_SYSV_ABI*)(void*);
    using FreeFn      = void (PS4_SYSV_ABI*)(void*, void*);
    using DtorFn      = void (PS4_SYSV_ABI*)(void*);
    using ExecFn      = void (PS4_SYSV_ABI*)(void*);
    using PushFinFn   = void (PS4_SYSV_ABI*)(void*, void*);
    using NotifyFn    = void (PS4_SYSV_ABI*)(void*, std::uint32_t);
    using GetAllocFn  = void* (PS4_SYSV_ABI*)(void*);
    using LogErr3Fn   = void (PS4_SYSV_ABI*)(const void*, int, const void*);

    void* q_mtx = pool + 0x30;
    auto** q_mtx_vtbl = *reinterpret_cast<void***>(q_mtx);
    reinterpret_cast<LockFn>(q_mtx_vtbl[0x18 / 8])(q_mtx, 0xffffffffu);

    std::uint8_t* task = nullptr;
    if (*reinterpret_cast<const std::uint64_t*>(pool + 0x20) != 0ULL) {
        auto* sentinel = *reinterpret_cast<std::uint8_t**>(pool + 0x18);
        auto* node     = *reinterpret_cast<std::uint8_t**>(sentinel + 0x00);
        task = *reinterpret_cast<std::uint8_t**>(node + 0x10);
        if (node != sentinel) {
            auto* next = *reinterpret_cast<std::uint8_t**>(node + 0x00);
            auto* prev = *reinterpret_cast<std::uint8_t**>(node + 0x08);
            *reinterpret_cast<std::uint8_t**>(prev + 0x00) = next;
            *reinterpret_cast<std::uint8_t**>(next + 0x08) = prev;
            void* node_alloc = *reinterpret_cast<void**>(pool + 0x28);
            auto** na_vtbl   = *reinterpret_cast<void***>(node_alloc);
            reinterpret_cast<FreeFn>(na_vtbl[0x70 / 8])(node_alloc, node);
            --(*reinterpret_cast<std::uint64_t*>(pool + 0x20));
        }
    }
    MaybeInstallEzNodeCache(pool);

    q_mtx_vtbl = *reinterpret_cast<void***>(q_mtx);
    reinterpret_cast<UnlockFn>(q_mtx_vtbl[0x28 / 8])(q_mtx);

    if (!task) {
        return 0u;
    }

    auto** task_vtbl = *reinterpret_cast<void***>(task);
    reinterpret_cast<ExecFn>(task_vtbl[0x10 / 8])(task);

    const bool opt = NativeOptActive();
    if (auto* comp = *reinterpret_cast<std::uint8_t**>(task + 0x08)) {
        const std::int32_t prev_rem =
            reinterpret_cast<std::atomic<std::int32_t>*>(comp + 0x30)
                ->fetch_sub(1, std::memory_order_acq_rel);
        if (prev_rem <= 1) {
            if (opt) {
                GameEngine_DLBinaryEvent_Set(comp + 0x10, 1u);
            } else {
                ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*, std::uint8_t)>(0x0207e780ULL)(comp + 0x10, 1u);
            }
        }

        if (auto* comp_unref = *reinterpret_cast<std::uint8_t**>(task + 0x08)) {
            const std::int32_t prev_ref =
                reinterpret_cast<std::atomic<std::int32_t>*>(comp_unref + 0x08)
                    ->fetch_sub(1, std::memory_order_acq_rel);
            if (prev_ref == 1) {
                auto** c_vtbl = *reinterpret_cast<void***>(comp_unref);
                reinterpret_cast<DtorFn>(c_vtbl[0])(comp_unref);
            } else if (prev_ref <= 0) {
                ResolveFn<LogErr3Fn>(0x020b55b0ULL)(
                    nullptr, 0x3e, GuestPtr<void>(kVmaStrDlRefUnrefErr));
            }
            *reinterpret_cast<void**>(task + 0x08) = nullptr;
        }
    }

    const std::int32_t disp = *reinterpret_cast<const std::int32_t*>(task + 0x10);
    if (disp == 2) {
        // Caller retains ownership.
    } else if (disp == 1) {
        void* task_slot = task;
        void* fin_mtx = pool + 0x70;
        auto** fm_vtbl = *reinterpret_cast<void***>(fin_mtx);
        reinterpret_cast<LockFn>(fm_vtbl[0x18 / 8])(fin_mtx, 0xffffffffu);
        ResolveFn<PushFinFn>(0x02032780ULL)(pool + 0x50, &task_slot);
        fm_vtbl = *reinterpret_cast<void***>(fin_mtx);
        reinterpret_cast<UnlockFn>(fm_vtbl[0x28 / 8])(fin_mtx);
        void* fin_sig = pool + 0x90;
        auto** fs_vtbl = *reinterpret_cast<void***>(fin_sig);
        reinterpret_cast<NotifyFn>(fs_vtbl[0x28 / 8])(fin_sig, 0x43u);
    } else if (disp == 0) {
        void* task_alloc = ResolveFn<GetAllocFn>(0x0207b720ULL)(task);
        auto** tv = *reinterpret_cast<void***>(task);
        reinterpret_cast<DtorFn>(tv[0])(task);
        auto** av = *reinterpret_cast<void***>(task_alloc);
        reinterpret_cast<FreeFn>(av[0x70 / 8])(task_alloc, task);
    } else {
        ResolveFn<LogErr3Fn>(0x020b55b0ULL)(
            GuestPtr<void>(kVmaStrEzWorkFile), 0x168, GuestPtr<void>(kVmaStrEzWorkUnknown));
    }

    return 1u;
}

// ============================================================================
// [73] 0x02032200 (215 B) — DLTaskWorkerPool::FlushAndWake
//
// Mode 1 (1:1 Parity): allocates a 0x50-byte wake task per worker in `[pool+0xd0]`
// and pushes it via `0x0208b660` (`WorkerPushTask`).
// Mode 2 (NativeOpt): on the 4 verified synchronous `Flush+Wait` sites on
// `MOMainThread` (`WorldChrMan C_Wait1/C_Wait3` `0x1917e9f`/`0x191839f` and
// `0x1e392f0`/`0x1e393c0`), sizes worker wakes to `min(workers, q_size - 1)` and
// immediately helps drain `[pool + 0x18]` via `PopAndExecuteOneTask` instead of
// idling `~0.105 ms` waiting for sleeping `CSChrThread` workers to wake from futex.
// Async/background callers keep exact stock wake behavior.
// ============================================================================
struct DlPoolFlushTrace {
    std::uint64_t wake_ns = 0ULL;
    std::uint64_t p0_ns   = 0ULL;
    std::uint64_t rest_ns = 0ULL;
    std::uint64_t helped  = 0ULL;
};

// Internal implementation shared by guest detour `0x02032200` and native
// `GameEngine_WorldChrMan_StepActive` (which passes `sync_help` directly
// without depending on `__builtin_return_address(0)`).
static void DLTaskWorkerPool_FlushAndWakeImpl(void* pool_ptr, bool sync_help,
                                              DlPoolFlushTrace* trace = nullptr) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    std::uint64_t q_hint = 0ULL;
    std::uint64_t max_wakes = ~0ULL;

    const bool deep = DeepXRayEnabled();
    if (sync_help) {
        q_hint = reinterpret_cast<const std::atomic<std::uint64_t>*>(pool + 0x20)
                     ->load(std::memory_order_acquire);
        if (deep) {
            g_s5_xray.dlpool_sync_flushes.fetch_add(1ULL, std::memory_order_relaxed);
            g_s5_xray.dlpool_q_sum.fetch_add(q_hint, std::memory_order_relaxed);
        }
        if (q_hint == 0ULL) {
            return;
        }
        // Adaptive sync wake sizing:
        //   q == 1    -> 0 wakes (MOMainThread executes immediately; 0 allocs/futexes)
        //   q == 2..3 -> 1 worker + main (2 threads)
        //   q >= 4    -> min(4, q - 1) workers + main (up to 5 threads so MOMainThread
        //                only handles ~20% of large Bonfire batches while keeping DlEv ~3 us)
        if (q_hint == 1ULL) {
            max_wakes = 0ULL;
        } else if (q_hint <= 3ULL) {
            max_wakes = 1ULL;
        } else {
            const std::uint64_t need = q_hint - 1ULL;
            max_wakes = (need > 4ULL) ? 4ULL : need;
        }
    }

    const std::uint64_t t_wk0 = (trace != nullptr) ? NowNs() : 0ULL;
    if (max_wakes > 0ULL) {
        auto* sentinel = *reinterpret_cast<std::uint8_t**>(pool + 0xd0);
        auto* cur      = *reinterpret_cast<std::uint8_t**>(sentinel + 0x00);
        if (cur != sentinel) {
            auto** cached_alloc_slot = GuestPtr<void*>(kVmaDlPoolCachedAlloc);
            const std::uintptr_t wake_cb_vtbl   = ResolveVma(kVmaDlPoolWakeCbVtbl);
            const std::uintptr_t wake_task_vtbl = ResolveVma(kVmaDlPoolWakeTaskVtbl);
            using GetHeapFn  = std::uint8_t* (PS4_SYSV_ABI*)();
            using AllocFn    = void* (PS4_SYSV_ABI*)(void*, std::size_t);
            using PushTaskFn = void (PS4_SYSV_ABI*)(void*, void*);
            auto fn_push = ResolveFn<PushTaskFn>(0x0208b660ULL);

            std::uint64_t wakes_sent = 0ULL;
            for (; cur != sentinel && wakes_sent < max_wakes;
                 cur = *reinterpret_cast<std::uint8_t**>(cur + 0x00)) {
                auto* entry = *reinterpret_cast<std::uint8_t**>(cur + 0x10);
                auto* worker = *reinterpret_cast<std::uint8_t**>(entry + 0x18);
                if (!worker) {
                    continue;
                }
                void* alloc = *cached_alloc_slot;
                if (!alloc) {
                    alloc = ResolveFn<GetHeapFn>(0x0207bbf0ULL)() + 0x458;
                    *cached_alloc_slot = alloc;
                }
                auto** a_vtbl = *reinterpret_cast<void***>(alloc);
                auto* wake_obj = static_cast<std::uint8_t*>(
                    reinterpret_cast<AllocFn>(a_vtbl[0x50 / 8])(alloc, 0x50u));
                if (wake_obj) {
                    *reinterpret_cast<void**>(wake_obj + 0x38)         = wake_obj;
                    *reinterpret_cast<std::uintptr_t*>(wake_obj + 0x00) = wake_task_vtbl;
                    *reinterpret_cast<void**>(wake_obj + 0x08)         = nullptr;
                    *reinterpret_cast<std::uint32_t*>(wake_obj + 0x10) = 0u;
                    *reinterpret_cast<std::uint32_t*>(wake_obj + 0x14) = 1u;
                    *reinterpret_cast<std::uintptr_t*>(wake_obj + 0x18) = wake_cb_vtbl;
                    *reinterpret_cast<std::uint32_t*>(wake_obj + 0x30) = 0u;
                    auto* list_self = wake_obj + 0x40;
                    *reinterpret_cast<void**>(wake_obj + 0x48)         = list_self;
                    *reinterpret_cast<void**>(wake_obj + 0x40)         = list_self;
                    *reinterpret_cast<void**>(wake_obj + 0x08) =
                        *reinterpret_cast<void**>(worker + 0x70);
                }
                fn_push(worker, wake_obj);
                ++wakes_sent;
            }
            if (deep && sync_help && wakes_sent != 0ULL) {
                g_s5_xray.dlpool_wakes_sent.fetch_add(wakes_sent, std::memory_order_relaxed);
            }
        }
    }
    const std::uint64_t t_wk1 = (trace != nullptr) ? NowNs() : 0ULL;
    if (trace != nullptr) {
        trace->wake_ns = t_wk1 - t_wk0;
    }

    if (sync_help) {
        std::uint64_t helped = 0ULL;
        if (q_hint == 1ULL) {
            if (GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(pool) != 0u) {
                ++helped;
                if (trace != nullptr) {
                    trace->p0_ns = NowNs() - t_wk1;
                }
            }
        } else {
            if (trace != nullptr) {
                if (GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(pool) != 0u) {
                    ++helped;
                    const std::uint64_t t_p0 = NowNs();
                    trace->p0_ns = t_p0 - t_wk1;
                    while (GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(pool) != 0u) {
                        ++helped;
                    }
                    trace->rest_ns = NowNs() - t_p0;
                }
            } else {
                while (GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(pool) != 0u) {
                    ++helped;
                }
            }
        }
        if (trace != nullptr) {
            trace->helped = helped;
        }
        if (deep && helped != 0ULL) {
            g_s5_xray.dlpool_main_helped.fetch_add(helped, std::memory_order_relaxed);
        }
    }
}

void PS4_SYSV_ABI GameEngine_DLTaskWorkerPool_FlushAndWake(void* pool_ptr) noexcept {
    bool sync_help = false;
    if (NativeOptActive() && g_ge_image_base != 0) {
        const auto ret_addr = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
        if (ret_addr >= g_ge_image_base && ret_addr < g_ge_image_base + 0x6000000ULL) {
            const std::uint64_t caller_vma =
                static_cast<std::uint64_t>(ret_addr - g_ge_image_base);
            sync_help = (caller_vma == 0x01917e9fULL || // WorldChrMan C_Wait1
                         caller_vma == 0x0191839fULL || // WorldChrMan C_Wait3
                         caller_vma == 0x01e392f0ULL || // 0x01e392a0 sync wave
                         caller_vma == 0x01e393c0ULL);  // 0x01e39370 sync wave
        }
    }
    DLTaskWorkerPool_FlushAndWakeImpl(pool_ptr, sync_help);
}

// ============================================================================
// 0x020368c0 (232 B) — DLAdaptiveMutex::Lock
//
// Exact state-machine parity with `eboot.bin`: bits 0..39 = owner (low 40 bits
// of `scePthreadSelf`), bits 40..63 = sleeper count, `+0x08` = spin budget in
// TSC ticks, `+0x10` = sleep semaphore handle, `+0x18` = atomic lock word.
// Stock code executes a no-op `lock cmpxchg` with its own value on every spin
// iteration (causing severe MESI cache-line ping-pong across `CSChrThread`
// workers). Here we spin on a plain relaxed load + `_mm_pause()`, executing
// CAS only to acquire or count in as a sleeper.
// ============================================================================
std::int32_t PS4_SYSV_ABI GameEngine_DLAdaptiveMutex_Lock(void* mtx_ptr) noexcept {
    auto* m = static_cast<std::uint8_t*>(mtx_ptr);
    constexpr std::uintptr_t kVmaPthreadSelf = 0x02bbfe78ULL;
    constexpr std::uintptr_t kVmaWaitSema    = 0x02bbec78ULL;
    constexpr std::uintptr_t kVmaPanic       = 0x020b55b0ULL;
    constexpr std::uintptr_t kVmaPanicFile   = 0x0493b017ULL;
    constexpr std::uintptr_t kVmaPanicText   = 0x0493b0cbULL;
    constexpr std::uint64_t kOwnerMask       = 0x000000ffffffffffULL;
    constexpr std::uint64_t kSleepersMask    = 0xffffff0000000000ULL;
    constexpr std::uint64_t kOneSleeper      = 0x0000010000000000ULL;

    using SelfFn     = std::uint64_t (PS4_SYSV_ABI*)();
    using WaitSemaFn = std::int32_t (PS4_SYSV_ABI*)(std::uint64_t sema, std::int32_t need,
                                                    void* timeout);
    using PanicFn    = void (PS4_SYSV_ABI*)(const void* file, std::int32_t line,
                                            const void* text, ...);

    const std::uint64_t self = ResolveFn<SelfFn>(kVmaPthreadSelf)();
    auto* word = reinterpret_cast<std::atomic<std::uint64_t>*>(m + 0x18);
    std::uint64_t old = word->load(std::memory_order_relaxed);
    // Uncontended fast-path: acquire without issuing 2x __rdtsc() or reading spin budget.
    {
        const std::uint64_t owner = old & kOwnerMask;
        if (owner == 0ULL || owner == self) [[likely]] {
            const std::uint64_t want = (old & kSleepersMask) | (self & kOwnerMask);
            if (word->compare_exchange_weak(old, want, std::memory_order_acquire,
                                            std::memory_order_relaxed)) [[likely]] {
                return 0;
            }
        }
    }

    const std::uint64_t start = __rdtsc();
    std::uint64_t now = start;
    std::uint64_t until =
        start + static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    *reinterpret_cast<const std::int32_t*>(m + 0x08)));

    for (;;) {
        const std::uint64_t owner = old & kOwnerMask;
        if (owner == 0ULL || owner == self) {
            const std::uint64_t want = (old & kSleepersMask) | (self & kOwnerMask);
            if (word->compare_exchange_weak(old, want, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
                return 0;
            }
            continue;
        }
        if (now < until) {
            _mm_pause();
            now = __rdtsc();
            until = start + static_cast<std::uint64_t>(static_cast<std::int64_t>(
                                *reinterpret_cast<const std::int32_t*>(m + 0x08)));
            old = word->load(std::memory_order_relaxed);
            continue;
        }
        if (!word->compare_exchange_weak(old, old + kOneSleeper, std::memory_order_acquire,
                                         std::memory_order_relaxed)) {
            continue;
        }
        const std::uint64_t sema = *reinterpret_cast<const std::uint64_t*>(m + 0x10);
        if (ResolveFn<WaitSemaFn>(kVmaWaitSema)(sema, 1, nullptr) != 0) {
            ResolveFn<PanicFn>(kVmaPanic)(GuestPtr<const void>(kVmaPanicFile), 0xa9,
                                          GuestPtr<const void>(kVmaPanicText));
        }
        return 0;
    }
}

// ============================================================================
// 0x01fbde30 (654 B) — Parallel Streamed Resource Copy (`ez_copy`)
//
// Stock PS4 code splits a streamed resource copy into page-aligned CSEzWork
// jobs (for slow PS4 write-combined memory) and returns a work group that
// `SprjFileStep::STEP_Update` blocks on (7-27 ms hitches on PC). On PC system
// RAM, copying inline with write-watch notification before/after `memmove`
// completes in microseconds and returns `*group = 0` ("nothing to wait for").
// ============================================================================
std::uint64_t* PS4_SYSV_ABI GameEngine_EzCopy_ParallelCopy(
    std::uint64_t* group, std::uint64_t unused1, std::uint64_t pool,
    void* dst, const void* src, std::size_t n) noexcept {
    static const bool enabled = [] {
        const char* e = std::getenv("BB_EZ_COPY");
        return !(e && e[0] == '0');
    }();
    if (!enabled || !NativeOptActive()) {
        static std::atomic<void*> orig_fn{nullptr};
        void* fn = orig_fn.load(std::memory_order_acquire);
        if (!fn) {
            fn = GetOriginalTrampolineByVma(0x01fbde30ULL);
            orig_fn.store(fn, std::memory_order_release);
        }
        if (fn) {
            using OrigFn = std::uint64_t* (PS4_SYSV_ABI*)(std::uint64_t*, std::uint64_t,
                                                          std::uint64_t, void*, const void*,
                                                          std::size_t);
            return reinterpret_cast<OrigFn>(fn)(group, unused1, pool, dst, src, n);
        }
    }
    if (group) {
        *group = 0ULL;
    }
    if (!dst || !src || n == 0u) {
        return group;
    }
    runtime_memory_note_write(reinterpret_cast<std::uintptr_t>(dst), static_cast<std::uint64_t>(n));
    std::memmove(dst, src, n);
    runtime_memory_note_write(reinterpret_cast<std::uintptr_t>(dst), static_cast<std::uint64_t>(n));
    return group;
}

// ============================================================================
// 0x011d7030 (150 B) — GX Render-Path Flush Wait (`flush_wait`)
//
// Stock code spins in a tight loop without `pause` or `yield` waiting for the
// GPU command processor label at `*(ctx + 0xc30)` to reach `*(ctx + 0x3400)-1`,
// starving the command processor thread on <= 6-core CPUs during area loads.
// ============================================================================
void PS4_SYSV_ABI GameEngine_GX_FlushWait(void* ctx_ptr) noexcept {
    auto* ctx = static_cast<const std::uint8_t*>(ctx_ptr);
    const std::uint64_t submitted =
        *reinterpret_cast<const volatile std::uint64_t*>(ctx + 0x3400);
    if (submitted == 0ULL) {
        return;
    }
    const auto* done =
        *reinterpret_cast<const volatile std::uint64_t* const*>(ctx + 0x0c30);
    const std::uint64_t want = submitted - 1ULL;
    if (*done >= want) {
        return;
    }
    const unsigned pause_limit = LowCoreCountCpu() ? 256u : 2048u;
    std::chrono::steady_clock::time_point t0{};
    bool t0_init = false;
    bool logged = false;
    for (unsigned i = 0; *done < want; ++i) {
        if (i < pause_limit) {
            _mm_pause();
        } else {
            if (!t0_init) {
                t0 = std::chrono::steady_clock::now();
                t0_init = true;
            }
            if (i < pause_limit + 64u) {
                std::this_thread::yield();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            if (!logged && (i & 255u) == 0u &&
                std::chrono::steady_clock::now() - t0 > std::chrono::seconds(1)) {
                logged = true;
                std::printf("[GameEngine] GX_FlushWait: waited >1s for flush %llu (done=%llu)\n",
                            static_cast<unsigned long long>(want),
                            static_cast<unsigned long long>(*done));
            }
        }
    }
}

// ============================================================================
// 0x028fe7c0 (3,634 B) & 0x028fe2e0 (821 B) — CSMovieIns::Draw & Close
//
// Upstream FromSoft race fix: `CSMovieIns` mutates GX's immediate context
// (shaders, CB rename map) on the main thread while `GXRenderThread` is still
// executing the previous frame's batch on that same immediate context. Wait for
// `GXRenderThread`'s idle event (`[GX+0x348]+0x68`) in 100 ms steps (bounded
// 5 s) whenever called from a thread other than `GXRenderThread`.
// ============================================================================
namespace {

bool MovieDrawWaitEnabled() noexcept {
    static const bool enabled = [] {
        const char* e = std::getenv("BB_MOVIE_DRAW_WAIT");
        return !(e && e[0] == '0');
    }();
    return enabled;
}

std::uint8_t* GetGxRenderThreadAndImmediate(void*& out_immediate) noexcept {
    constexpr std::uintptr_t kVmaGxManager = 0x055406c8ULL;
    auto* gx = *GuestPtr<std::uint8_t*>(kVmaGxManager);
    if (!gx) {
        out_immediate = nullptr;
        return nullptr;
    }
    auto* wrapper = *reinterpret_cast<std::uint8_t**>(gx + 0x10);
    out_immediate = wrapper ? *reinterpret_cast<void**>(wrapper + 0x08) : nullptr;
    return wrapper ? *reinterpret_cast<std::uint8_t**>(gx + 0x348) : nullptr;
}

void WaitGxRenderThreadIdleForMovie(std::uint8_t* rt) noexcept {
    if (!rt || !MovieDrawWaitEnabled()) {
        return;
    }
    auto* idle_event = rt + 0x68;
    const auto is_idle = [idle_event]() noexcept {
        return (*reinterpret_cast<const volatile std::uint32_t*>(idle_event + 0x18) & 2u) != 0u;
    };
    if (is_idle()) {
        return;
    }
    // Never deadlock if called from GXRenderThread itself.
    auto* rt_thread = *reinterpret_cast<std::uint8_t**>(rt + 0x08);
    if (rt_thread) {
        using SelfFn = std::uint64_t (PS4_SYSV_ABI*)();
        const std::uint64_t self = ResolveFn<SelfFn>(0x02bbfe78ULL)();
        if (*reinterpret_cast<const std::uint64_t*>(rt_thread + 0x18) == self) {
            return;
        }
    }
    auto** ev_vtbl = *reinterpret_cast<void***>(idle_event);
    using WaitFn = std::uint64_t (PS4_SYSV_ABI*)(void* ev, std::uint32_t timeout_us);
    auto fn_wait = reinterpret_cast<WaitFn>(ev_vtbl[0x18 / 8]);
    const auto t0 = std::chrono::steady_clock::now();
    while (!is_idle()) {
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) {
            break;
        }
        fn_wait(idle_event, 100000u);
    }
}

} // namespace

std::uint64_t PS4_SYSV_ABI GameEngine_MoviePlayer_Draw(void* player, void* ctx,
                                                       void* out_view) noexcept {
    void* immediate = nullptr;
    if (auto* rt = GetGxRenderThreadAndImmediate(immediate); rt && ctx && ctx == immediate) {
        WaitGxRenderThreadIdleForMovie(rt);
    }
    static std::atomic<void*> orig_fn{nullptr};
    void* fn = orig_fn.load(std::memory_order_acquire);
    if (!fn) {
        fn = GetOriginalTrampolineByVma(0x028fe7c0ULL);
        orig_fn.store(fn, std::memory_order_release);
    }
    using DrawFn = std::uint64_t (PS4_SYSV_ABI*)(void*, void*, void*);
    return fn ? reinterpret_cast<DrawFn>(fn)(player, ctx, out_view) : 0ULL;
}

std::uint64_t PS4_SYSV_ABI GameEngine_MoviePlayer_Close(void* player) noexcept {
    void* immediate = nullptr;
    if (auto* rt = GetGxRenderThreadAndImmediate(immediate)) {
        WaitGxRenderThreadIdleForMovie(rt);
    }
    static std::atomic<void*> orig_fn{nullptr};
    void* fn = orig_fn.load(std::memory_order_acquire);
    if (!fn) {
        fn = GetOriginalTrampolineByVma(0x028fe2e0ULL);
        orig_fn.store(fn, std::memory_order_release);
    }
    using CloseFn = std::uint64_t (PS4_SYSV_ABI*)(void*);
    return fn ? reinterpret_cast<CloseFn>(fn)(player) : 0ULL;
}

// ============================================================================
// 0x022d11d0 (1,072 B) — RenderQueue::Partition (DS3 PC Tail-Run Split)
//
// Bloodborne's 31-entry partition table (`0x0513ae90`) leaves opaque/G-buffer
// runs `0x3e/0` (entry 17) and `0x3e/5` (entry 19) with `cap=0, per=0` (1 giant
// un-splittable chunk, blocking both multi-chunk splitting and work-stealing).
// Dark Souls III PC sets `entry 17: cap=5, per=10` and `entry 19: cap=3, per=10`.
// When called from `parallel_for` (`0x00ec7846`) with `n >= 40` items in those
// two runs, apply the DS3 PC limits (falling back to stock table on chunk-table
// overflow so the 63-slot table never overflows).
// ============================================================================
namespace {

constexpr std::uintptr_t kVmaRqTable         = 0x0513ae90ULL;
constexpr std::uintptr_t kVmaRqFromParForRet = 0x00ec7846ULL;
constexpr std::uint32_t kRqTableEntries      = 31u;
constexpr std::uint32_t kRqTableEntryBytes   = 0x24u;
constexpr std::uint32_t kRqChunkMax          = 0x3fu;
constexpr std::uint32_t kRqTailItems         = 40u;

std::uint32_t g_rq_cut_table[(kRqTableEntries + 1u) * 9u]{};
std::once_flag g_rq_cut_once;

bool RqSplitEnabled() noexcept {
    static const bool enabled = [] {
        const char* e = std::getenv("BB_RQ_SPLIT");
        return !(e && e[0] == '0');
    }();
    return enabled;
}

void EnsureRqCutTable() noexcept {
    std::call_once(g_rq_cut_once, [] {
        const auto* src = GuestPtr<const std::uint32_t>(kVmaRqTable);
        std::memcpy(g_rq_cut_table, src, sizeof(g_rq_cut_table));
        // Entry 17 (`0x3e/0`): cap = 5, per = 10; Entry 19 (`0x3e/5`): cap = 3, per = 10.
        g_rq_cut_table[17u * 9u + 3u] = 5u;
        g_rq_cut_table[17u * 9u + 4u] = 10u;
        g_rq_cut_table[19u * 9u + 3u] = 3u;
        g_rq_cut_table[19u * 9u + 4u] = 10u;
    });
}

inline const std::uint8_t* RqEntryOf(std::uint32_t key, const std::uint8_t* table) noexcept {
    const std::uint32_t cat = (key >> 22) & 0x3fu;
    const std::uint32_t sub = (key >> 16) & 0x3fu;
    const std::uint8_t* e = table;
    for (std::uint32_t j = 0; j < kRqTableEntries; ++j, e += kRqTableEntryBytes) {
        const std::uint32_t lo   = *reinterpret_cast<const std::uint32_t*>(e + 0);
        const std::uint32_t next = *reinterpret_cast<const std::uint32_t*>(e + kRqTableEntryBytes);
        if (lo <= cat && next > cat) {
            const std::uint32_t s = *reinterpret_cast<const std::uint32_t*>(e + 4);
            if (s == 0xffffffffu || lo != cat || s <= sub) {
                return e;
            }
        } else if (lo == cat && next == cat &&
                   *reinterpret_cast<const std::uint32_t*>(e + 4) <= sub &&
                   *reinterpret_cast<const std::uint32_t*>(e + kRqTableEntryBytes + 4) > sub) {
            return e;
        }
    }
    return nullptr;
}

inline void RqPutChunk(std::uint8_t* q, std::uint32_t at, std::uint32_t first,
                       std::uint32_t last, std::uint32_t size, const std::uint8_t* e) noexcept {
    std::uint8_t* c = q + 0x30u + static_cast<std::size_t>(at) * 0x18u;
    *reinterpret_cast<std::uint32_t*>(c + 0x00) = first;
    *reinterpret_cast<std::uint32_t*>(c + 0x04) = last;
    *reinterpret_cast<std::uint32_t*>(c + 0x08) = size;
    *reinterpret_cast<std::uint32_t*>(c + 0x0c) = *reinterpret_cast<const std::uint32_t*>(e + 0x18);
    *reinterpret_cast<std::uint32_t*>(c + 0x10) = *reinterpret_cast<const std::uint32_t*>(e + 0x1c);
    *(c + 0x14) = *(e + 0x20);
}

std::uint32_t RunRqPartition(std::uint8_t* q, std::uint32_t first, std::uint32_t last,
                             std::uint32_t max_chunks, const std::uint8_t* table,
                             bool tail_only, bool& out_overflow) noexcept {
    const auto* game_table = GuestPtr<const std::uint8_t>(kVmaRqTable);
    const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(q + 0x10);
    const std::uint32_t end = (count > last) ? last : count;
    const auto* items = *reinterpret_cast<const std::uint8_t* const*>(q + 0x08);
    const std::uint32_t before = *reinterpret_cast<const std::uint32_t*>(q + 0x630);
    std::uint32_t n_chunks = before;
    const std::uint8_t* cur = nullptr;
    const std::uint8_t* prev = nullptr;
    std::uint32_t start = first;
    bool overflow = false;

    for (std::uint32_t i = first; i < end;) {
        const std::uint8_t* item = items + static_cast<std::size_t>(i) * 0x18u;
        const std::uint8_t* next = nullptr;
        if (!prev) {
            next = RqEntryOf(*reinterpret_cast<const std::uint32_t*>(item), table);
        } else {
            const std::uint32_t key = *reinterpret_cast<const std::uint32_t*>(item);
            const std::uint32_t x = *reinterpret_cast<const std::uint32_t*>(prev) ^ key;
            if (x <= 0x0fffffffu && (x & 0x0fc00000u) == 0u && (x & 0x3f0000u) == 0u) {
                next = cur;
            } else {
                next = RqEntryOf(key, table);
                if (!next || next != cur) {
                    const std::uint32_t n = i - start;
                    if (n == 0u) {
                        start = i;
                    } else {
                        const std::uint8_t* lim = cur;
                        if (tail_only && cur) {
                            const auto idx = static_cast<std::uint32_t>((cur - table) / kRqTableEntryBytes);
                            if ((idx == 17u || idx == 19u) && n < kRqTailItems) {
                                lim = game_table + (cur - table);
                            }
                        }
                        std::uint32_t cut = 1u;
                        std::uint32_t least = 5u;
                        if (lim) {
                            const std::uint32_t per = *reinterpret_cast<const std::uint32_t*>(lim + 0x10);
                            least = *reinterpret_cast<const std::uint32_t*>(lim + 0x14);
                            if (per == 0u) {
                                cut = *reinterpret_cast<const std::uint32_t*>(lim + 0x08);
                            } else {
                                const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(lim + 0x0c);
                                cut = n / per + ((n % per != 0u) ? 1u : 0u);
                                if (cap < cut) {
                                    cut = cap;
                                }
                                if (cut == 0u) {
                                    cut = 1u;
                                }
                            }
                        }
                        const std::uint32_t by_least = (least != 0u) ? (n / least) : 0u;
                        const std::uint32_t chunks = (cut < by_least) ? cut : by_least;
                        if (max_chunks < 2u || chunks < 2u) {
                            if (cur) {
                                RqPutChunk(q, n_chunks, start, i, n, cur);
                                ++n_chunks;
                            }
                            start = i;
                        } else if (*(q + 0x634) != 0u) {
                            std::uint32_t grain = n / chunks;
                            if (grain <= 10u) {
                                grain = 10u;
                            }
                            if (n < 10u) {
                                grain = n;
                            }
                            RqPutChunk(q, n_chunks, start, i, grain, cur);
                            ++n_chunks;
                            start = i;
                        } else if (chunks + n_chunks > kRqChunkMax - 1u) {
                            overflow = true;
                            break;
                        } else {
                            const std::uint32_t base_sz = n / chunks;
                            const std::uint32_t longer = n % chunks;
                            std::uint32_t at = start;
                            for (std::uint32_t k = 0u; k != chunks; ++k) {
                                const std::uint32_t s = base_sz + ((k < longer) ? 1u : 0u);
                                RqPutChunk(q, n_chunks + k, at, at + s, s, cur);
                                at += s;
                            }
                            start = at;
                            n_chunks += chunks;
                        }
                    }
                }
            }
        }
        prev = item;
        ++i;
        cur = next;
        if (n_chunks >= kRqChunkMax) {
            if (i < end) {
                overflow = true;
            }
            break;
        }
    }

    out_overflow = overflow;
    std::uint8_t* c = q + 0x30u + static_cast<std::size_t>(n_chunks) * 0x18u;
    *reinterpret_cast<std::uint32_t*>(c + 0x00) = start;
    *reinterpret_cast<std::uint32_t*>(c + 0x04) = end;
    *reinterpret_cast<std::uint32_t*>(c + 0x08) = end - start;
    if (cur) {
        *reinterpret_cast<std::uint32_t*>(c + 0x0c) = *reinterpret_cast<const std::uint32_t*>(cur + 0x18);
        *reinterpret_cast<std::uint32_t*>(c + 0x10) = *reinterpret_cast<const std::uint32_t*>(cur + 0x1c);
        *(c + 0x14) = *(cur + 0x20);
    } else {
        *reinterpret_cast<std::uint64_t*>(c + 0x0c) = 0xffffffff00000012ULL;
        *(c + 0x14) = 0u;
    }
    const std::uint32_t made = (n_chunks + 1u) - before;
    *reinterpret_cast<std::uint32_t*>(q + 0x630) = n_chunks + 1u;
    return made;
}

} // namespace

std::uint32_t PS4_SYSV_ABI GameEngine_RenderQueue_Partition(void* q_ptr, std::uint32_t first,
                                                            std::uint32_t last,
                                                            std::uint32_t max_chunks) noexcept {
    const auto ret_addr = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    const bool from_par_for =
        (g_ge_image_base != 0) && (ret_addr == ResolveVma(kVmaRqFromParForRet));

    if (!NativeOptActive() || !RqSplitEnabled() || !from_par_for) {
        static std::atomic<void*> orig_fn{nullptr};
        void* fn = orig_fn.load(std::memory_order_acquire);
        if (!fn) {
            fn = GetOriginalTrampolineByVma(0x022d11d0ULL);
            orig_fn.store(fn, std::memory_order_release);
        }
        using PartFn = std::uint32_t (PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t,
                                                     std::uint32_t);
        return fn ? reinterpret_cast<PartFn>(fn)(q_ptr, first, last, max_chunks) : 0u;
    }

    EnsureRqCutTable();
    auto* q = static_cast<std::uint8_t*>(q_ptr);
    const std::uint32_t before = *reinterpret_cast<const std::uint32_t*>(q + 0x630);

    bool overflow = false;
    // M4-5: Skip tail-run cuts when capped at <= 60 FPS (where coarse chunks have lower job overhead),
    // unless explicitly forced with BB_RQ_SPLIT=force.
    static const bool rq_force_split = [] {
        const char* e = std::getenv("BB_RQ_SPLIT");
        return e && std::strcmp(e, "force") == 0;
    }();
    const int eff_cap = BbFrameRate::EffectiveLimit();
    const bool skip_low_cap = !rq_force_split && (eff_cap > 0 && eff_cap <= 60);
    if (skip_low_cap) {
        std::uint32_t made_stock = RunRqPartition(
            q, first, last, max_chunks, GuestPtr<const std::uint8_t>(kVmaRqTable), false, overflow);
        return made_stock;
    }

    const std::uint32_t made = RunRqPartition(
        q, first, last, max_chunks, reinterpret_cast<const std::uint8_t*>(g_rq_cut_table), true,
        overflow);
    if (!overflow) {
        return made;
    }

    // Overflow fallback: reset write cursor and re-run with stock partition table.
    *reinterpret_cast<std::uint32_t*>(q + 0x630) = before;
    bool ignored_overflow = false;
    return RunRqPartition(q, first, last, max_chunks, GuestPtr<const std::uint8_t>(kVmaRqTable),
                          false, ignored_overflow);
}

// M4-5: Longest-first chunk push (`0x0ec7810`) on high-FPS frames where tail-run cuts are active.
// Dispatches the heaviest chunks first so the last worker finishes earlier (eliminating tail skew).
namespace {

bool RqPushLongestEnabled() noexcept {
    static const bool enabled = [] {
        const char* e = std::getenv("BB_RQ_PUSH");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    return enabled;
}

void SortChunksLongestFirst(std::uint8_t* chunks_begin, std::uint32_t count) noexcept {
    if (count < 2u || count > 64u) {
        return;
    }
    constexpr std::size_t kChunkBytes = 0x18u;
    std::uint32_t lens[64];
    std::uint8_t recs[64][kChunkBytes];
    std::uint8_t order[64];
    for (std::uint32_t k = 0u; k < count; ++k) {
        const std::uint8_t* c = chunks_begin + static_cast<std::size_t>(k) * kChunkBytes;
        const std::uint32_t f = *reinterpret_cast<const std::uint32_t*>(c + 0x00u);
        const std::uint32_t l = *reinterpret_cast<const std::uint32_t*>(c + 0x04u);
        lens[k] = (l > f) ? (l - f) : 0u;
        std::memcpy(recs[k], c, kChunkBytes);
        order[k] = static_cast<std::uint8_t>(k);
    }
    for (std::uint32_t k = 1u; k < count; ++k) {
        const std::uint8_t o = order[k];
        std::uint32_t j = k;
        while (j > 0u && lens[order[j - 1u]] < lens[o]) {
            order[j] = order[j - 1u];
            --j;
        }
        order[j] = o;
    }
    for (std::uint32_t k = 0u; k < count; ++k) {
        std::memcpy(chunks_begin + static_cast<std::size_t>(k) * kChunkBytes, recs[order[k]],
                    kChunkBytes);
    }
}

} // namespace

std::uint32_t PS4_SYSV_ABI GameEngine_RenderQueue_ParallelFor(void* q_ptr, void* ctx_ptr,
                                                              std::uint32_t first,
                                                              std::uint32_t last,
                                                              std::uint32_t limit) noexcept {
    using ParForFn = std::uint32_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t,
                                                   std::uint32_t);
    auto call_orig = [&]() -> std::uint32_t {
        static std::atomic<void*> orig_fn{nullptr};
        void* fn = orig_fn.load(std::memory_order_acquire);
        if (!fn) {
            fn = GetOriginalTrampolineByVma(0x00ec7810ULL);
            orig_fn.store(fn, std::memory_order_release);
        }
        return fn ? reinterpret_cast<ParForFn>(fn)(q_ptr, ctx_ptr, first, last, limit) : 0u;
    };

    const int eff_cap = BbFrameRate::EffectiveLimit();
    if (!NativeOptActive() || !RqSplitEnabled() || !RqPushLongestEnabled() ||
        (eff_cap > 0 && eff_cap <= 60) || !q_ptr) {
        return call_orig();
    }

    auto* q = static_cast<std::uint8_t*>(q_ptr);
    using PartVfn = std::uint32_t (PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t, std::uint32_t);
    auto* vtbl = *reinterpret_cast<void* const* const*>(q);
    // Invoke virtual Partition (slot 3 -> +0x18). Because this call returns into our host function
    // rather than guest 0x0ec7846, call GameEngine_RenderQueue_Partition directly when vtbl[3]
    // points to 0x022d11d0 so our tail-run cuts remain active!
    std::uint32_t n = 0u;
    if (vtbl && reinterpret_cast<std::uintptr_t>(vtbl[3]) == ResolveVma(0x022d11d0ULL)) {
        EnsureRqCutTable();
        const std::uint32_t before_p = *reinterpret_cast<const std::uint32_t*>(q + 0x630u);
        bool overflow = false;
        n = RunRqPartition(q, first, last, limit,
                           reinterpret_cast<const std::uint8_t*>(g_rq_cut_table), true, overflow);
        if (overflow) {
            *reinterpret_cast<std::uint32_t*>(q + 0x630u) = before_p;
            bool ignored = false;
            n = RunRqPartition(q, first, last, limit, GuestPtr<const std::uint8_t>(kVmaRqTable),
                               false, ignored);
        }
    } else if (vtbl && vtbl[3]) {
        n = reinterpret_cast<PartVfn>(vtbl[3])(q_ptr, first, last, limit);
    } else {
        return call_orig();
    }

    struct ParForFunctor {
        std::uint64_t vtable;
        void* ctx;
        void* queue;
    };
    ParForFunctor functor{ResolveVma(0x052ea060ULL), ctx_ptr, q_ptr};
    const auto gx = *GuestPtr<const std::uintptr_t>(0x055406c8ULL);
    if (!gx) {
        return n;
    }
    const std::uintptr_t jobs = gx + 0x278u;
    const std::uint32_t participants =
        *reinterpret_cast<const std::uint32_t*>(gx + 0x280u);
    const bool sorted = (*GuestPtr<const std::uint8_t>(0x05122754ULL)) != 0u;
    const std::uint32_t total = *reinterpret_cast<const std::uint32_t*>(q + 0x630u);
    std::uint32_t i = (total >= n) ? (total - n) : 0u;
    if (sorted && total > i + 1u) {
        std::uint8_t* b = q + 0x30u + static_cast<std::size_t>(i) * 0x18u;
        const std::uint32_t sort_count = (total - 1u) - i;
        SortChunksLongestFirst(b, sort_count);
    }

    using VoidFn = std::uint64_t (PS4_SYSV_ABI*)();
    using JobForFn = std::uint64_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t);
    using PushFn = std::uint64_t (PS4_SYSV_ABI*)(std::uintptr_t, std::uint64_t, std::uint32_t);
    using WakeFn = std::uint64_t (PS4_SYSV_ABI*)(std::uintptr_t, std::uint32_t, std::uint32_t);
    using BarrierFn = std::uint64_t (PS4_SYSV_ABI*)(std::uintptr_t);

    ResolveFn<VoidFn>(0x021b6fe0ULL)();
    const auto job_for = ResolveFn<JobForFn>(0x021b7010ULL);
    const auto push_job = ResolveFn<PushFn>(0x021b8af0ULL);
    for (; i < *reinterpret_cast<const std::uint32_t*>(q + 0x630u); ++i) {
        const std::uint8_t* c = q + 0x30u + static_cast<std::size_t>(i) * 0x18u;
        std::uint32_t worker = 0u;
        if ((*GuestPtr<const std::uint8_t>(0x05122754ULL)) != 0u &&
            *reinterpret_cast<const std::uint32_t*>(c + 0x10u) <= 5u && participants > 0u) {
            worker = i % participants;
        }
        struct RangeDesc {
            std::uint32_t first;
            std::uint32_t last;
            std::uint32_t grain;
        };
        const std::uint32_t rf = *reinterpret_cast<const std::uint32_t*>(c + 0x00u);
        const std::uint32_t rl = *reinterpret_cast<const std::uint32_t*>(c + 0x04u);
        const std::int32_t span = static_cast<std::int32_t>(rl - rf);
        const std::int32_t sz = *reinterpret_cast<const std::int32_t*>(c + 0x08u);
        RangeDesc range{rf, rl, static_cast<std::uint32_t>(span > sz ? sz : span)};
        const std::uint64_t job = job_for(&functor, &range, worker);
        push_job(jobs, job, worker);
    }
    ResolveFn<VoidFn>(0x021b7000ULL)();
    ResolveFn<WakeFn>(0x021b8670ULL)(jobs, 0u, limit);
    ResolveFn<BarrierFn>(0x021b8710ULL)(jobs);
    return n;
}

// ============================================================================
// 0x02277780 (1,744 B) & 0x02277e50 (2,207 B) — 30 Hz Water Interaction Gate
//
// Bloodborne integrates GXWaterInteractionHeightMap with a fixed step (dt=0.003)
// once per rendered frame, causing 2x/4x wave speed and wasted GPU passes at
// 60/120+ FPS. Gate updates to 30 steps/sec of GXWorld game time (`+0x78cc`),
// undoing height-map ring rotation on held frames, preserving latest impulses,
// and stepping immediately when the screen-space camera crosses a whole unit.
// ============================================================================
namespace {

constexpr std::uintptr_t kVmaGxWorld = 0x05540dd8ULL;
constexpr float kWaterStepSec        = 1.0f / 30.0f;
constexpr float kWaterThresholdSec   = 0.75f * kWaterStepSec;
constexpr int kWaterMaxManagers      = 4;
constexpr int kWaterMaxGrids         = 32;

enum WaterStepKind : std::uint8_t { kWaterSkip = 0, kWaterStart, kWaterTime, kWaterCamera };

struct WaterManagerGate {
    std::atomic<std::uintptr_t> manager{0};
    bool started = false;
    bool have_camera = false;
    bool decided = false;
    bool waiting = false;
    float last_time = 0.0f;
    float banked = 0.0f;
    float camera_x = 0.0f;
    float camera_z = 0.0f;
    WaterStepKind why = kWaterSkip;
    int turned = 0;
    std::uint8_t* grids[kWaterMaxGrids]{};
};

WaterManagerGate g_water_gates[kWaterMaxManagers]{};
std::atomic<bool> g_water_task_seen{false};

bool WaterGateEnabled() noexcept {
    static const bool enabled = [] {
        const char* e = std::getenv("BB_WATER_GATE");
        return !(e && e[0] == '0');
    }();
    return enabled;
}

inline float WaterTrunc(float x) noexcept {
    return (std::fabs(x) < 1e7f) ? static_cast<float>(static_cast<long long>(x)) : x;
}

WaterManagerGate* FindWaterGate(std::uintptr_t mgr, bool claim) noexcept {
    for (WaterManagerGate& g : g_water_gates) {
        std::uintptr_t cur = g.manager.load(std::memory_order_acquire);
        if (cur == mgr) {
            return &g;
        }
        if (cur == 0 && claim &&
            (g.manager.compare_exchange_strong(cur, mgr, std::memory_order_acq_rel) || cur == mgr)) {
            return &g;
        }
    }
    return nullptr;
}

inline void WaterTurnRound(std::uint8_t* grid) noexcept {
    auto* map    = *reinterpret_cast<void**>(grid + 0x10);
    auto* last   = *reinterpret_cast<void**>(grid + 0xd0);
    auto* before = *reinterpret_cast<void**>(grid + 0xd8);
    *reinterpret_cast<void**>(grid + 0x10) = before;
    *reinterpret_cast<void**>(grid + 0xd0) = map;
    *reinterpret_cast<void**>(grid + 0xd8) = last;
}

inline void WaterTurnBack(std::uint8_t* grid) noexcept {
    auto* map    = *reinterpret_cast<void**>(grid + 0x10);
    auto* last   = *reinterpret_cast<void**>(grid + 0xd0);
    auto* before = *reinterpret_cast<void**>(grid + 0xd8);
    *reinterpret_cast<void**>(grid + 0x10) = last;
    *reinterpret_cast<void**>(grid + 0xd0) = before;
    *reinterpret_cast<void**>(grid + 0xd8) = map;
}

inline bool WaterUpdateRuns(const std::uint8_t* mgr) noexcept {
    return *(mgr + 0x78) != 0u && *reinterpret_cast<const void* const*>(mgr + 0x68) != nullptr;
}

bool WaterCollectGrids(const std::uint8_t* mgr, WaterManagerGate& g) noexcept {
    g.turned = 0;
    if (!WaterUpdateRuns(mgr)) {
        return true;
    }
    auto add = [&](std::uint8_t* grid) noexcept -> bool {
        if (!grid || *reinterpret_cast<void**>(grid + 0x10) == nullptr || *(grid + 0x30) != 3u) {
            return true;
        }
        if (g.turned >= kWaterMaxGrids) {
            return false;
        }
        g.grids[g.turned++] = grid;
        return true;
    };
    auto* none = *reinterpret_cast<std::uint8_t* const*>(mgr + 0x68);
    auto* first = *reinterpret_cast<std::uint8_t* const* const*>(mgr + 0x18);
    auto* end   = *reinterpret_cast<std::uint8_t* const* const*>(mgr + 0x20);
    for (auto* it = first; it < end; ++it) {
        std::uint8_t* holder = *it;
        if (!holder || *(holder + 0x18) == 0u || holder == none) {
            continue;
        }
        if (!add(*reinterpret_cast<std::uint8_t**>(holder))) {
            return false;
        }
    }
    if (auto* screen = *reinterpret_cast<std::uint8_t* const*>(mgr + 0x60)) {
        return add(*reinterpret_cast<std::uint8_t**>(screen));
    }
    return true;
}

void WaterRequeueImpulses(const std::uint8_t* mgr) noexcept {
    auto* first = *reinterpret_cast<std::uint8_t* const* const*>(mgr + 0x40);
    auto* end   = *reinterpret_cast<std::uint8_t* const* const*>(mgr + 0x48);
    for (auto* it = first; it < end; ++it) {
        std::uint8_t* surf = *it;
        if (!surf) {
            continue;
        }
        auto* taken  = *reinterpret_cast<std::uint8_t**>(surf + 0x98);
        auto* queued = *reinterpret_cast<std::uint8_t**>(surf + 0xa0);
        if (!taken || !queued || taken == queued) {
            continue;
        }
        const auto t_first = *reinterpret_cast<std::uintptr_t*>(taken + 0x08);
        const auto t_end   = *reinterpret_cast<std::uintptr_t*>(taken + 0x10);
        if (t_end <= t_first) {
            continue;
        }
        const std::size_t bytes = t_end - t_first;
        const auto q_first = *reinterpret_cast<std::uintptr_t*>(queued + 0x08);
        const auto q_end   = *reinterpret_cast<std::uintptr_t*>(queued + 0x10);
        const auto q_room  = *reinterpret_cast<std::uintptr_t*>(queued + 0x18);
        if (q_end > q_first) {
            *reinterpret_cast<std::uintptr_t*>(taken + 0x10) = t_first;
        } else if (q_end >= q_first && q_room >= q_end && (q_room - q_end) >= bytes) {
            std::memmove(reinterpret_cast<void*>(q_end), reinterpret_cast<const void*>(t_first), bytes);
            *reinterpret_cast<std::uintptr_t*>(queued + 0x10) = q_end + bytes;
            *reinterpret_cast<std::uintptr_t*>(taken + 0x10) = t_first;
        } else if (q_end == q_first &&
                   *reinterpret_cast<std::uint64_t*>(taken + 0x20) ==
                       *reinterpret_cast<std::uint64_t*>(queued + 0x20)) {
            for (std::size_t off = 0x08; off <= 0x18; off += 0x08) {
                const std::uint64_t tmp = *reinterpret_cast<std::uint64_t*>(taken + off);
                *reinterpret_cast<std::uint64_t*>(taken + off) =
                    *reinterpret_cast<std::uint64_t*>(queued + off);
                *reinterpret_cast<std::uint64_t*>(queued + off) = tmp;
            }
        } else {
            *reinterpret_cast<std::uintptr_t*>(taken + 0x10) = t_first;
        }
    }
}

} // namespace

std::uint64_t PS4_SYSV_ABI GameEngine_Water_Update(void* mgr_ptr) noexcept {
    static std::atomic<void*> orig_fn{nullptr};
    void* fn = orig_fn.load(std::memory_order_acquire);
    if (!fn) {
        fn = GetOriginalTrampolineByVma(0x02277780ULL);
        orig_fn.store(fn, std::memory_order_release);
    }
    using UpdateFn = std::uint64_t (PS4_SYSV_ABI*)(void*);
    auto game = reinterpret_cast<UpdateFn>(fn);
    if (!game) {
        return 0ULL;
    }

    auto* gx_world = *GuestPtr<const std::uint8_t*>(kVmaGxWorld);
    if (!NativeOptActive() || !WaterGateEnabled() || !gx_world || !mgr_ptr ||
        !g_water_task_seen.load(std::memory_order_relaxed)) {
        return game(mgr_ptr);
    }
    auto* m = FindWaterGate(reinterpret_cast<std::uintptr_t>(mgr_ptr), true);
    if (!m) {
        return game(mgr_ptr);
    }
    auto* mgr = static_cast<std::uint8_t*>(mgr_ptr);
    if (m->waiting) {
        WaterRequeueImpulses(mgr);
    }
    m->waiting = false;
    m->decided = true;
    m->turned = 0;

    const float now = *reinterpret_cast<const float*>(gx_world + 0x78cc);
    if (!m->started || !(now >= m->last_time) || (now - m->last_time) > 1.0f) {
        m->started = true;
        m->last_time = now;
        m->banked = 0.0f;
        m->have_camera = false;
        m->why = kWaterStart;
    } else {
        m->banked += (now - m->last_time);
        m->last_time = now;
        if (m->banked >= kWaterThresholdSec) {
            m->banked -= kWaterStepSec;
            if (m->banked > kWaterStepSec) {
                m->banked = kWaterStepSec;
            }
            m->why = kWaterTime;
        } else {
            m->why = kWaterSkip;
        }
    }

    if (m->why != kWaterSkip) {
        return game(mgr_ptr);
    }
    if (!WaterCollectGrids(mgr, *m)) {
        m->why = kWaterTime;
        m->turned = 0;
        return game(mgr_ptr);
    }
    m->waiting = WaterUpdateRuns(mgr);
    const std::uint64_t r = game(mgr_ptr);
    for (int i = m->turned - 1; i >= 0; --i) {
        WaterTurnBack(m->grids[i]);
    }
    return r;
}

std::uint64_t PS4_SYSV_ABI GameEngine_Water_Task(void* self, void* context, void* param) noexcept {
    static std::atomic<void*> orig_fn{nullptr};
    void* fn = orig_fn.load(std::memory_order_acquire);
    if (!fn) {
        fn = GetOriginalTrampolineByVma(0x02277e50ULL);
        orig_fn.store(fn, std::memory_order_release);
    }
    using TaskFn = std::uint64_t (PS4_SYSV_ABI*)(void*, void*, void*);
    auto game = reinterpret_cast<TaskFn>(fn);
    if (!game) {
        return 0ULL;
    }

    g_water_task_seen.store(true, std::memory_order_relaxed);
    const std::uintptr_t mgr_addr =
        param ? *reinterpret_cast<const std::uintptr_t*>(param) : 0;
    auto* m = (NativeOptActive() && WaterGateEnabled() && mgr_addr != 0)
                  ? FindWaterGate(mgr_addr, false)
                  : nullptr;
    if (!m || !m->decided) {
        return game(self, context, param);
    }
    m->decided = false;

    const auto* mgr = reinterpret_cast<const std::uint8_t*>(mgr_addr);
    bool scroll = (*(mgr + 0x79) != 0u);
    float cx = 0.0f;
    float cz = 0.0f;
    const auto* cam =
        context ? *reinterpret_cast<const std::uint8_t* const*>(
                      static_cast<const std::uint8_t*>(context) + 0x3f8)
                : nullptr;
    if (scroll && cam) {
        cx = WaterTrunc(*reinterpret_cast<const float*>(cam + 0x30));
        cz = WaterTrunc(*reinterpret_cast<const float*>(cam + 0x38));
    } else {
        scroll = false;
    }

    WaterStepKind why = m->why;
    if (why == kWaterSkip) {
        if (!scroll || (m->have_camera && cx == m->camera_x && cz == m->camera_z)) {
            return 0ULL;
        }
        why = kWaterCamera;
        m->banked -= kWaterStepSec;
        if (m->banked < -kWaterStepSec) {
            m->banked = -kWaterStepSec;
        }
    }
    if (scroll) {
        m->have_camera = true;
        m->camera_x = cx;
        m->camera_z = cz;
    }
    if (m->why == kWaterSkip) {
        for (int i = 0; i < m->turned; ++i) {
            WaterTurnRound(m->grids[i]);
        }
        m->waiting = false;
    }
    m->turned = 0;
    return game(self, context, param);
}

// ============================================================================
// [172] 0x012f0f90 (2,459 B) — Emevd_Step (Module 05 Stage 5 Batch 8)
//
// Full 1:1 port of the main EMEVD event manager step:
//   1. Map-load transition reset (`world_chr->state_a6c == 3 -> 4 -> 5`)
//   2. Network EMEVD packet pump (`pause_0x60 <= 0`)
//   3. Sorted pending-event merge into `events_0x00`
//   4. Active event evaluation loop (`events_0x00`) with stack-scoped,
//      single-tick `EmevdTickCache` (Chalice-safe, zero cross-frame state)
//   5. Dead-event sweep (`ev[0x2e] & 1`)
// ============================================================================
void PS4_SYSV_ABI GameEngine_Emevd_Step(void* mgr_ptr, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(mgr_ptr);
    const bool opt = NativeOptActive();

    using AssertFn    = void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*);
    using GetAllocFn  = void* (PS4_SYSV_ABI*)(void*);
    using FreeMemFn   = void (PS4_SYSV_ABI*)(void*, void*);
    using EventDtorFn = void (PS4_SYSV_ABI*)(void*);
    using EventTypeFn = std::int32_t (PS4_SYSV_ABI*)(void*, std::int32_t);
    using EventTickFn = void (PS4_SYSV_ABI*)(void*, void*);
    using EventResetFn = void (PS4_SYSV_ABI*)(void*);
    using EventNetFn  = void (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, void*, std::uint32_t);

    auto find_emevd_def = [](const std::uint8_t* bank, std::uint32_t target_id) noexcept -> const std::uint8_t* {
        if (!bank) {
            return nullptr;
        }
        const auto* hdr = *reinterpret_cast<const std::uint8_t* const*>(bank + 0x08);
        if (!hdr) {
            return nullptr;
        }
        const std::uint32_t off0c = (*reinterpret_cast<const std::uint32_t*>(hdr + 0x0c) + 15u) & ~15u;
        const std::int32_t count  = *reinterpret_cast<const std::int32_t*>(hdr + 0x10);
        const auto* table         = hdr + off0c;
        std::int32_t lo = 0;
        std::int32_t hi = count - 1;
        while (lo <= hi) {
            const std::int32_t mid = (lo + hi) >> 1;
            const std::uint32_t id = *reinterpret_cast<const std::uint32_t*>(table + static_cast<std::size_t>(mid) * 8u);
            if (id == target_id) {
                const std::int32_t idx =
                    *reinterpret_cast<const std::int32_t*>(table + static_cast<std::size_t>(mid) * 8u + 4u);
                if (idx >= 0 && static_cast<std::uint32_t>(idx) < static_cast<std::uint32_t>(count)) {
                    const std::uint64_t def_off = *reinterpret_cast<const std::uint64_t*>(hdr + 0x18);
                    return hdr + def_off + static_cast<std::uint64_t>(idx) * 0x30u;
                }
                return nullptr;
            }
            if (id < target_id) {
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        return nullptr;
    };

    auto prune_type2_list = [&](std::uint8_t* head) noexcept -> std::uint8_t* {
        std::uint8_t* new_head = nullptr;
        std::uint8_t* new_tail = nullptr;
        for (auto* cur = head; cur != nullptr;) {
            auto* next = *reinterpret_cast<std::uint8_t**>(cur + 0x70);
            auto** vt = *reinterpret_cast<void***>(cur);
            if (reinterpret_cast<EventTypeFn>(vt[0x40 / 8])(cur, 0) == 2) {
                void* alloc = ResolveFn<GetAllocFn>(0x0207b720ULL)(cur);
                vt = *reinterpret_cast<void***>(cur);
                reinterpret_cast<EventDtorFn>(vt[0])(cur);
                auto** avt = *reinterpret_cast<void***>(alloc);
                reinterpret_cast<FreeMemFn>(avt[0x70 / 8])(alloc, cur);
            } else {
                if (new_head == nullptr) {
                    new_head = cur;
                } else {
                    *reinterpret_cast<std::uint8_t**>(new_tail + 0x70) = cur;
                }
                new_tail = cur;
            }
            cur = next;
        }
        if (new_tail != nullptr) {
            *reinterpret_cast<std::uint8_t**>(new_tail + 0x70) = nullptr;
        }
        return new_head;
    };

    // Phase 1: Map-load transition check (`world_chr->state_a6c`: 4->5 or 3->rebuild->4).
    if (auto* wcm = *GuestPtr<std::uint8_t*>(0x0553e878ULL); wcm != nullptr) {
        const std::int32_t st = *reinterpret_cast<const std::int32_t*>(wcm + 0xa6c);
        if (st == 4) {
            *reinterpret_cast<std::int32_t*>(wcm + 0xa6c) = 5;
        } else if (st == 3) {
            auto** slot108 = GuestPtr<std::uint8_t*>(0x0553b108ULL);
            auto* obj108 = *slot108;
            if (!obj108) {
                ResolveFn<AssertFn>(0x020b55b0ULL)(GuestPtr<void>(0x0493b369ULL), 0xb1,
                                                   GuestPtr<void>(0x0493b3bdULL),
                                                   GuestPtr<void>(0x0493b1abULL));
                obj108 = *slot108;
            }
            auto** arr = *reinterpret_cast<void***>(obj108 + 0x20);
            for (std::size_t i = 1u; i < 0x29u; ++i) {
                if (void* p = arr[i]) {
                    void* alloc = ResolveFn<GetAllocFn>(0x0207b720ULL)(p);
                    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0130ec50ULL)(p);
                    auto** avt = *reinterpret_cast<void***>(alloc);
                    reinterpret_cast<FreeMemFn>(avt[0x70 / 8])(alloc, p);
                    arr[i] = nullptr;
                }
            }

            auto* g678 = *GuestPtr<std::uint8_t*>(0x05556678ULL);
            if (g678[0x1761] == 0u && g678[0x176a] == 0u) {
                auto** slot100 = GuestPtr<void*>(0x0553b100ULL);
                void* eflag_mgr = *slot100;
                if (!eflag_mgr) {
                    ResolveFn<AssertFn>(0x020b55b0ULL)(GuestPtr<void>(0x0493b369ULL), 0xb1,
                                                       GuestPtr<void>(0x0493b3bdULL),
                                                       GuestPtr<void>(0x0493b19aULL));
                    eflag_mgr = *slot100;
                }
                ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x013bd470ULL)(eflag_mgr);

                *reinterpret_cast<std::uint8_t**>(self + 0x00) =
                    prune_type2_list(*reinterpret_cast<std::uint8_t**>(self + 0x00));
                *reinterpret_cast<std::uint8_t**>(self + 0x08) =
                    prune_type2_list(*reinterpret_cast<std::uint8_t**>(self + 0x08));

                auto* sent = *reinterpret_cast<std::uint8_t**>(self + 0x18);
                auto* qcur = *reinterpret_cast<std::uint8_t**>(sent);
                while (qcur != sent) {
                    auto* node = qcur;
                    qcur = *reinterpret_cast<std::uint8_t**>(node);
                    auto* req = *reinterpret_cast<std::uint8_t**>(node + 0x10);
                    if (node != sent) {
                        auto* prev = *reinterpret_cast<std::uint8_t**>(node + 0x08);
                        *reinterpret_cast<std::uint8_t**>(prev) = qcur;
                        *reinterpret_cast<std::uint8_t**>(qcur + 0x08) = prev;
                        void* lalloc = *reinterpret_cast<void**>(self + 0x28);
                        auto** avt = *reinterpret_cast<void***>(lalloc);
                        reinterpret_cast<FreeMemFn>(avt[0x70 / 8])(lalloc, node);
                        *reinterpret_cast<std::uint64_t*>(self + 0x20) -= 1ULL;
                    }
                    if (auto* bank = *reinterpret_cast<std::uint8_t**>(req + 0x20)) {
                        const std::uint32_t req_id = *reinterpret_cast<const std::uint32_t*>(req + 0x00);
                        struct EmevdDefPair {
                            void* bank;
                            const void* def;
                        };
                        EmevdDefPair pair{bank, find_emevd_def(bank, req_id)};
                        if (pair.def != nullptr) {
                            using SpawnFn = void (PS4_SYSV_ABI*)(void*, std::int32_t, std::int32_t,
                                                                 void*, void*, std::uint32_t,
                                                                 std::uint32_t);
                            ResolveFn<SpawnFn>(0x012efd00ULL)(
                                self, 0, *reinterpret_cast<const std::int32_t*>(req + 0x04), &pair,
                                *reinterpret_cast<void**>(req + 0x10),
                                *reinterpret_cast<const std::uint32_t*>(req + 0x18),
                                *reinterpret_cast<const std::uint32_t*>(req + 0x08));
                        }
                    }
                    if (req != nullptr) {
                        void* req_alloc = ResolveFn<GetAllocFn>(0x0207b720ULL)(req);
                        *reinterpret_cast<std::uint32_t*>(req + 0x18) = 0u;
                        if (void* buf = *reinterpret_cast<void**>(req + 0x10)) {
                            auto* tls_free = GuestTlsSlot<std::uint8_t>(0x053e44a8ULL);
                            void* balloc = *reinterpret_cast<void**>(tls_free + 0x10);
                            *reinterpret_cast<void**>(tls_free + 0x10) = nullptr;
                            if (!balloc) {
                                balloc = ResolveFn<GetAllocFn>(0x0207b720ULL)(buf);
                                if (!balloc) {
                                    ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(
                                        0x020b55b0ULL)(GuestPtr<void>(0x0493bac3ULL), 0x64,
                                                       GuestPtr<void>(0x04940207ULL));
                                }
                            }
                            auto** bvt = *reinterpret_cast<void***>(balloc);
                            reinterpret_cast<FreeMemFn>(bvt[0x70 / 8])(balloc, buf);
                            *reinterpret_cast<void**>(req + 0x10) = nullptr;
                        }
                        auto** rvt = *reinterpret_cast<void***>(req_alloc);
                        reinterpret_cast<FreeMemFn>(rvt[0x70 / 8])(req_alloc, req);
                    }
                    sent = *reinterpret_cast<std::uint8_t**>(self + 0x18);
                }

                // Clear queued list sentinel (mirrors 0x12f13f0..0x12f1436).
                auto* rem = *reinterpret_cast<std::uint8_t**>(sent);
                *reinterpret_cast<std::uint8_t**>(sent) = sent;
                *reinterpret_cast<std::uint8_t**>(sent + 0x08) = sent;
                *reinterpret_cast<std::uint64_t*>(self + 0x20) = 0ULL;
                while (rem != sent) {
                    auto* nxt = *reinterpret_cast<std::uint8_t**>(rem);
                    void* lalloc = *reinterpret_cast<void**>(self + 0x28);
                    auto** avt = *reinterpret_cast<void***>(lalloc);
                    reinterpret_cast<FreeMemFn>(avt[0x70 / 8])(lalloc, rem);
                    rem = nxt;
                }

                // Reset type-1 events in `events_0x00`.
                for (auto* ev = *reinterpret_cast<std::uint8_t**>(self + 0x00); ev != nullptr;
                     ev = *reinterpret_cast<std::uint8_t**>(ev + 0x70)) {
                    auto** vt = *reinterpret_cast<void***>(ev);
                    if (reinterpret_cast<EventTypeFn>(vt[0x40 / 8])(ev, 0) == 1) {
                        vt = *reinterpret_cast<void***>(ev);
                        reinterpret_cast<EventResetFn>(vt[0x18 / 8])(ev);
                    }
                }

                // Walk RB-tree `self+0x48` and spawn init event `1000000000` (`0x3b9aca00`).
                auto* map_sent = *reinterpret_cast<std::uint8_t**>(self + 0x48);
                for (auto* it = *reinterpret_cast<std::uint8_t**>(map_sent); it != map_sent;) {
                    if (auto* bank = *reinterpret_cast<std::uint8_t**>(it + 0x28)) {
                        const std::uint32_t map_id = *reinterpret_cast<const std::uint32_t*>(it + 0x20);
                        struct EmevdDefPair {
                            void* bank;
                            const void* def;
                        };
                        EmevdDefPair pair{bank, find_emevd_def(bank, 0x3b9aca00u)};
                        if (pair.def != nullptr) {
                            void* heap = *GuestPtr<void*>(0x05540420ULL);
                            auto** hvt = *reinterpret_cast<void***>(heap);
                            using AllocAlignFn = void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t);
                            auto* ev_obj = static_cast<std::uint8_t*>(
                                reinterpret_cast<AllocAlignFn>(hvt[0x58 / 8])(heap, 0xe0u, 0x10u));
                            if (ev_obj != nullptr) {
                                using CtorFn = void (PS4_SYSV_ABI*)(void*, std::int32_t, void*,
                                                                    void*, std::uint32_t, std::uint32_t);
                                ResolveFn<CtorFn>(0x012ec990ULL)(ev_obj, -1, &pair, nullptr, 0u, map_id);
                                const std::int32_t new_id = *reinterpret_cast<const std::int32_t*>(ev_obj + 0x28);
                                auto* phead = *reinterpret_cast<std::uint8_t**>(self + 0x08);
                                std::uint8_t* pprev = nullptr;
                                for (auto* pc = phead; pc != nullptr; pc = *reinterpret_cast<std::uint8_t**>(pc + 0x70)) {
                                    const std::int32_t cid = *reinterpret_cast<const std::int32_t*>(pc + 0x28);
                                    if (new_id == cid) {
                                        if (*reinterpret_cast<const std::int16_t*>(pc + 0x2c) < -1) {
                                            break;
                                        }
                                    } else if (new_id > cid) {
                                        break;
                                    }
                                    pprev = pc;
                                }
                                if (pprev == nullptr) {
                                    *reinterpret_cast<std::uint8_t**>(ev_obj + 0x70) = phead;
                                    *reinterpret_cast<std::uint8_t**>(self + 0x08) = ev_obj;
                                } else {
                                    *reinterpret_cast<std::uint8_t**>(ev_obj + 0x70) =
                                        *reinterpret_cast<std::uint8_t**>(pprev + 0x70);
                                    *reinterpret_cast<std::uint8_t**>(pprev + 0x70) = ev_obj;
                                }
                            }
                        }
                    }
                    // Standard Dinkumware RB-tree in-order increment.
                    if (it[0x19] == 0u) {
                        auto* right = *reinterpret_cast<std::uint8_t**>(it + 0x10);
                        if (right[0x19] == 0u) {
                            it = right;
                            while ((*reinterpret_cast<std::uint8_t**>(it))[0x19] == 0u) {
                                it = *reinterpret_cast<std::uint8_t**>(it);
                            }
                        } else {
                            auto* child = it;
                            auto* par = *reinterpret_cast<std::uint8_t**>(child + 0x08);
                            while (par[0x19] == 0u && child == *reinterpret_cast<std::uint8_t**>(par + 0x10)) {
                                child = par;
                                par = *reinterpret_cast<std::uint8_t**>(par + 0x08);
                            }
                            it = par;
                        }
                    }
                    map_sent = *reinterpret_cast<std::uint8_t**>(self + 0x48);
                }
            }

            auto** wcm_slot = GuestPtr<std::uint8_t*>(0x0553e878ULL);
            auto* wcm2 = *wcm_slot;
            if (!wcm2) {
                ResolveFn<AssertFn>(0x020b55b0ULL)(GuestPtr<void>(0x0493b369ULL), 0xb1,
                                                   GuestPtr<void>(0x0493b3bdULL),
                                                   GuestPtr<void>(0x0493b26bULL));
                wcm2 = *wcm_slot;
            }
            if (*reinterpret_cast<const std::int32_t*>(wcm2 + 0xa6c) == 3) {
                *reinterpret_cast<std::int32_t*>(wcm2 + 0xa6c) = 4;
            }
        }
    }

    // Phase 2: Network EMEVD message pump (`pause_0x60 <= 0`).
    if (*reinterpret_cast<const std::int32_t*>(self + 0x60) <= 0) {
        auto** slot290 = GuestPtr<std::uint8_t*>(0x05540290ULL);
        auto* net_mgr = *slot290;
        if (!net_mgr) {
            ResolveFn<AssertFn>(0x020b55b0ULL)(GuestPtr<void>(0x0493b369ULL), 0xb1,
                                               GuestPtr<void>(0x0493b3bdULL),
                                               GuestPtr<void>(0x0493a906ULL));
            net_mgr = *slot290;
        }
        auto* peer     = *reinterpret_cast<std::uint8_t**>(net_mgr + 0xf8);
        auto* peer_end = *reinterpret_cast<std::uint8_t**>(net_mgr + 0x100);
        if (peer != peer_end) {
            struct NetMsg {
                std::uint16_t kind;
                std::uint16_t arg_u16;
                std::uint32_t payload_sz;
                std::int32_t  ev_id;
                std::int16_t  slot_id;
                std::uint16_t pad;
                std::uint8_t  payload[0x100];
            };
            static_assert(offsetof(NetMsg, payload) == 0x10u);
            NetMsg msg{};
            using RecvFn = std::int32_t (PS4_SYSV_ABI*)(void*, void*, std::int32_t, void*, std::int32_t);
            auto** net_sys_slot = GuestPtr<void*>(0x0553d6d0ULL);
            while (peer != *reinterpret_cast<std::uint8_t**>(net_mgr + 0x100)) {
                while (ResolveFn<RecvFn>(0x01789200ULL)(*net_sys_slot, peer, 0x31, &msg, 0x100) > 0) {
                    if (msg.kind != 0u || msg.payload_sz >= 0xf1u) {
                        continue;
                    }
                    for (auto* ev = *reinterpret_cast<std::uint8_t**>(self + 0x00); ev != nullptr;) {
                        auto* nxt = *reinterpret_cast<std::uint8_t**>(ev + 0x70);
                        if (*reinterpret_cast<const std::int32_t*>(ev + 0x28) == msg.ev_id &&
                            *reinterpret_cast<const std::int16_t*>(ev + 0x2c) == msg.slot_id) {
                            auto** vt = *reinterpret_cast<void***>(ev);
                            reinterpret_cast<EventNetFn>(vt[0x28 / 8])(
                                ev, peer, msg.arg_u16, msg.payload, msg.payload_sz);
                        }
                        ev = nxt;
                    }
                }
                peer += 0x20;
            }
        }
    }

    // Phase 3: Merge sorted `pending_0x08` into sorted `events_0x00`.
    if (auto* pend = *reinterpret_cast<std::uint8_t**>(self + 0x08); pend != nullptr) {
        auto* head = *reinterpret_cast<std::uint8_t**>(self + 0x00);
        std::uint8_t* prev = nullptr;
        std::uint8_t* cur  = head;
        while (pend != nullptr) {
            auto* ins = pend;
            pend = *reinterpret_cast<std::uint8_t**>(ins + 0x70);
            const std::int32_t ins_id   = *reinterpret_cast<const std::int32_t*>(ins + 0x28);
            const std::int16_t ins_slot = *reinterpret_cast<const std::int16_t*>(ins + 0x2c);
            while (cur != nullptr) {
                const std::int32_t cid = *reinterpret_cast<const std::int32_t*>(cur + 0x28);
                if (ins_id == cid) {
                    if (ins_slot > *reinterpret_cast<const std::int16_t*>(cur + 0x2c)) {
                        break;
                    }
                } else if (ins_id > cid) {
                    break;
                }
                prev = cur;
                cur  = *reinterpret_cast<std::uint8_t**>(cur + 0x70);
            }
            if (prev == nullptr) {
                *reinterpret_cast<std::uint8_t**>(ins + 0x70) = head;
                *reinterpret_cast<std::uint8_t**>(self + 0x00) = ins;
                head = ins;
            } else {
                *reinterpret_cast<std::uint8_t**>(ins + 0x70) =
                    *reinterpret_cast<std::uint8_t**>(prev + 0x70);
                *reinterpret_cast<std::uint8_t**>(prev + 0x70) = ins;
            }
            prev = ins;
        }
        *reinterpret_cast<std::uint8_t**>(self + 0x08) = nullptr;
    }

    // Phase 4: Evaluate active events (`events_0x00`).
    auto* ev = *reinterpret_cast<std::uint8_t**>(self + 0x00);
    if (ev == nullptr) {
        *reinterpret_cast<std::uint8_t**>(self + 0x00) = nullptr;
        return;
    }

    EmevdTickCache tick_cache{};
    const std::uintptr_t vt_ev_tick = ResolveVma(0x05366810ULL);
    const std::uintptr_t vt_ev_std  = ResolveVma(0x05366880ULL);
    if (opt) {
        tl_emevd_tick_cache = &tick_cache;
    }

    for (; ev != nullptr;) {
        auto* next_ev = *reinterpret_cast<std::uint8_t**>(ev + 0x70);
        if (opt && next_ev != nullptr) {
            __builtin_prefetch(next_ev, 0, 1);
        }
        auto** vt = *reinterpret_cast<void***>(ev);
        const auto vt_addr = reinterpret_cast<std::uintptr_t>(vt);
        if (opt && vt_addr == vt_ev_tick) [[likely]] {
            GameEngine_EmevdEvent_Tick(ev, step_arg);
        } else if (opt && vt_addr == vt_ev_std) {
            GameEngine_EmevdEvent_UpdateThunk(ev, step_arg);
        } else {
            if (opt) {
                tl_emevd_tick_cache = nullptr;
            }
            reinterpret_cast<EventTickFn>(vt[0x10 / 8])(ev, step_arg);
            if (opt) {
                tick_cache.Invalidate();
                tl_emevd_tick_cache = &tick_cache;
            }
        }
        ev = next_ev;
    }

    if (opt) {
        tl_emevd_tick_cache = nullptr;
    }

    // Phase 5: Dead-event sweep (`ev[0x2e] & 1`).
    std::uint8_t* keep_head = nullptr;
    std::uint8_t* keep_tail = nullptr;
    for (auto* cur = *reinterpret_cast<std::uint8_t**>(self + 0x00); cur != nullptr;) {
        auto* next = *reinterpret_cast<std::uint8_t**>(cur + 0x70);
        if ((cur[0x2e] & 1u) != 0u) [[unlikely]] {
            void* alloc = ResolveFn<GetAllocFn>(0x0207b720ULL)(cur);
            auto** vt = *reinterpret_cast<void***>(cur);
            reinterpret_cast<EventDtorFn>(vt[0])(cur);
            auto** avt = *reinterpret_cast<void***>(alloc);
            reinterpret_cast<FreeMemFn>(avt[0x70 / 8])(alloc, cur);
        } else {
            if (keep_head == nullptr) {
                keep_head = cur;
            } else {
                *reinterpret_cast<std::uint8_t**>(keep_tail + 0x70) = cur;
            }
            keep_tail = cur;
        }
        cur = next;
    }
    if (keep_tail != nullptr) {
        *reinterpret_cast<std::uint8_t**>(keep_tail + 0x70) = nullptr;
    }
    *reinterpret_cast<std::uint8_t**>(self + 0x00) = keep_head;
}

// ============================================================================
// [173] 0x01450690 (752 B) — EmevdCond_DamageOrAct_Eval (vtable 0x536c460 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_DamageOrAct_Eval(void* cond_ptr, void* /*step_arg*/,
                                                        void* /*ev*/) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    auto** slot108 = GuestPtr<std::uint8_t*>(0x0553b108ULL);
    auto* mgr = *slot108;
    if (!mgr) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b1abULL));
        mgr = *slot108;
    }

    auto* list38 = *reinterpret_cast<std::uint8_t**>(mgr + 0x38);
    auto* sent38 = *reinterpret_cast<std::uint8_t**>(list38 + 0x10);
    auto* head38 = *reinterpret_cast<std::uint8_t**>(sent38);

    auto* list40 = *reinterpret_cast<std::uint8_t**>(mgr + 0x40);
    auto* sent40 = *reinterpret_cast<std::uint8_t**>(list40 + 0x10);
    auto* head40 = *reinterpret_cast<std::uint8_t**>(sent40);

    // Mode 2 fast-exit: 99% of calm frames have both transient hit/act lists empty.
    if (NativeOptActive() && head38 == sent38 && head40 == sent40) [[likely]] {
        cond[0x10] &= 0xfeu;
        return;
    }

    const std::int32_t target_id = *reinterpret_cast<const std::int32_t*>(cond + 0x2c);
    const std::int32_t filter_id = *reinterpret_cast<const std::int32_t*>(cond + 0x30);

    const std::uint8_t* rec1 = nullptr;
    for (auto* it = head38; it != sent38; it = *reinterpret_cast<std::uint8_t**>(it)) {
        const auto* r = *reinterpret_cast<const std::uint8_t* const*>(it + 0x10);
        if (*reinterpret_cast<const std::int32_t*>(r + 0x04) == target_id) {
            const std::int32_t k = *reinterpret_cast<const std::int32_t*>(r + 0x0c);
            if (k != -2 && (filter_id == -1 || k == filter_id)) {
                rec1 = r;
                break;
            }
        }
    }

    const std::uint8_t* rec2 = nullptr;
    for (auto* it = head40; it != sent40; it = *reinterpret_cast<std::uint8_t**>(it)) {
        const auto* r = *reinterpret_cast<const std::uint8_t* const*>(it + 0x10);
        if (*reinterpret_cast<const std::int32_t*>(r + 0x04) == target_id) {
            if (filter_id == -1 || *reinterpret_cast<const std::int32_t*>(r + 0x00) == filter_id) {
                rec2 = r;
                break;
            }
        }
    }

    std::uint8_t matched = 0u;
    if (rec1 != nullptr || rec2 != nullptr) {
        const std::uint32_t op = *reinterpret_cast<const std::uint32_t*>(cond + 0x28);
        switch (op) {
        case 0u:
            matched = 1u;
            break;
        case 1u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x1c) > 0) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x14) > 0)) ? 1u : 0u;
            break;
        case 2u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x20) > 0) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x18) > 0)) ? 1u : 0u;
            break;
        case 3u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x24) > 0) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x1c) > 0)) ? 1u : 0u;
            break;
        case 4u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x18) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec1 + 0x10) == 2) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x10) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec2 + 0x08) == 2)) ? 1u : 0u;
            break;
        case 5u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x18) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec1 + 0x10) == 1) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x10) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec2 + 0x08) == 1)) ? 1u : 0u;
            break;
        case 6u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x18) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec1 + 0x10) == 3) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x10) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec2 + 0x08) == 3)) ? 1u : 0u;
            break;
        case 7u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x18) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec1 + 0x10) == 4) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x10) > 0 &&
                        *reinterpret_cast<const std::int32_t*>(rec2 + 0x08) == 4)) ? 1u : 0u;
            break;
        case 8u:
            matched = ((rec1 && *reinterpret_cast<const std::int32_t*>(rec1 + 0x18) > 0) ||
                       (rec2 && *reinterpret_cast<const std::int32_t*>(rec2 + 0x10) > 0)) ? 1u : 0u;
            break;
        default:
            matched = 0u;
            break;
        }
    }
    cond[0x10] = static_cast<std::uint8_t>((cond[0x10] & 0xfeu) | matched);
}

// ============================================================================
// [174] 0x013189a0 (288 B) — EmevdHelper_IsEntityInRegion
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_EmevdHelper_IsEntityInRegion(void* mgr_ptr,
                                                                  std::int32_t entity_id,
                                                                  std::int32_t region_id) noexcept {
    if (bbcoop_active() && bbcoop_should_skip_entity_in_area(entity_id)) [[unlikely]] {
        return 0u;
    }
    if (!mgr_ptr || *reinterpret_cast<void* const*>(mgr_ptr) == nullptr) {
        return 0u;
    }
    auto** reg_slot = GuestPtr<std::uint8_t*>(0x0553b110ULL);
    auto* reg_mgr = *reg_slot;
    if (!reg_mgr) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0492f7eaULL));
        reg_mgr = *reg_slot;
    }

    const bool opt = NativeOptActive();
    void* region = nullptr;
    EmevdTickCache* const tc = opt ? tl_emevd_tick_cache : nullptr;
    EmevdTickCache::RegSlot* rslot = nullptr;
    if (tc != nullptr) {
        if (tc->region_mgr != reg_mgr) [[unlikely]] {
            tc->region_mgr = reg_mgr;
            for (auto& s : tc->reg) s.gen = 0u;
        }
        const std::uint32_t ur = static_cast<std::uint32_t>(region_id);
        rslot = &tc->reg[(ur ^ (ur >> 5)) & (EmevdTickCache::kRegSlots - 1u)];
        if (rslot->gen == tc->gen && rslot->region_id == region_id) [[likely]] {
            region = rslot->ptr;
        }
    }
    if (rslot == nullptr || rslot->gen != tc->gen || rslot->region_id != region_id) {
        const auto* sent = *reinterpret_cast<const std::uint8_t* const*>(reg_mgr + 0x10);
        const auto* lb   = sent;
        const auto* cur  = *reinterpret_cast<const std::uint8_t* const*>(sent + 0x08);
        while (cur[0x19] == 0u) {
            if (*reinterpret_cast<const std::int32_t*>(cur + 0x20) < region_id) {
                cur = *reinterpret_cast<const std::uint8_t* const*>(cur + 0x10);
            } else {
                lb  = cur;
                cur = *reinterpret_cast<const std::uint8_t* const*>(cur + 0x00);
            }
        }
        if (lb != sent && *reinterpret_cast<const std::int32_t*>(lb + 0x20) <= region_id) {
            region = *reinterpret_cast<void* const*>(lb + 0x28);
        }
        if (rslot != nullptr) {
            rslot->region_id = region_id;
            rslot->gen       = tc->gen;
            rslot->ptr       = region;
        }
    }
    if (!region) {
        return 0u;
    }

    auto* ent = static_cast<const std::uint8_t*>(
        opt ? GameEngine_WorldChrMan_FindEntityById(entity_id, 0, nullptr)
            : ResolveFn<void* (PS4_SYSV_ABI*)(std::int32_t, std::int32_t, std::int32_t*)>(
                  0x013c97a0ULL)(entity_id, 0, nullptr));
    if (!ent) {
        return 0u;
    }

    const auto* p58  = *reinterpret_cast<const std::uint8_t* const*>(ent + 0x58);
    const auto* p08  = *reinterpret_cast<const std::uint8_t* const*>(p58 + 0x08);
    const auto* p3b0 = *reinterpret_cast<const std::uint8_t* const*>(p08 + 0x3b0);
    const auto* p68  = *reinterpret_cast<const std::uint8_t* const*>(p3b0 + 0x68);
    alignas(16) float pos[4];
    std::memcpy(pos, p68 + 0x1e0, sizeof(pos));
    auto** rvt = *reinterpret_cast<void***>(region);
    using ContainsFn = std::uint8_t (PS4_SYSV_ABI*)(void*, const float*);
    return reinterpret_cast<ContainsFn>(rvt[0x10 / 8])(region, pos);
}

// ============================================================================
// [175] 0x017b6fe0 (264 B) — EmevdCond_InsideRegion_Eval (vtable 0x5387120 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_InsideRegion_Eval(void* cond_ptr, void* /*step_arg*/,
                                                         void* /*ev*/) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    auto** slot0c8 = GuestPtr<void*>(0x0553b0c8ULL);
    void* mgr = *slot0c8;
    if (!mgr) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b1d1ULL));
        mgr = *slot0c8;
    }
    const std::int32_t entity_id = *reinterpret_cast<const std::int32_t*>(cond + 0x2c);
    const std::int32_t region_id = *reinterpret_cast<const std::int32_t*>(cond + 0x30);
    const std::uint8_t val =
        NativeOptActive()
            ? GameEngine_EmevdHelper_IsEntityInRegion(mgr, entity_id, region_id)
            : ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, std::int32_t, std::int32_t)>(
                  0x013189a0ULL)(mgr, entity_id, region_id);
    ApplyEmevdEdgeCond4(cond, val);
}

// ============================================================================
// [176] 0x01314cc0 (360 B) — EmevdHelper_CheckEntityDist
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_EmevdHelper_CheckEntityDist(void* /*unused_rdi*/,
                                                                 std::int32_t ent_a,
                                                                 std::int32_t ent_b,
                                                                 float max_dist) noexcept {
    const bool opt = NativeOptActive();
    auto fetch_pos = [opt](std::int32_t eid, float out[4]) noexcept -> bool {
        auto* ent = static_cast<const std::uint8_t*>(
            opt ? GameEngine_WorldChrMan_FindEntityById(eid, 0, nullptr)
                : ResolveFn<void* (PS4_SYSV_ABI*)(std::int32_t, std::int32_t, std::int32_t*)>(
                      0x013c97a0ULL)(eid, 0, nullptr));
        if (ent != nullptr) {
            const auto* p58  = *reinterpret_cast<const std::uint8_t* const*>(ent + 0x58);
            const auto* p08  = *reinterpret_cast<const std::uint8_t* const*>(p58 + 0x08);
            const auto* p3b0 = *reinterpret_cast<const std::uint8_t* const*>(p08 + 0x3b0);
            const auto* p68  = *reinterpret_cast<const std::uint8_t* const*>(p3b0 + 0x68);
            std::memcpy(out, p68 + 0x1e0, 16u);
            return true;
        }
        auto* obj = static_cast<const std::uint8_t*>(
            ResolveFn<void* (PS4_SYSV_ABI*)(std::int32_t)>(0x013c99e0ULL)(eid));
        if (obj != nullptr) {
            out[0] = *reinterpret_cast<const float*>(obj + 0x24c);
            out[1] = *reinterpret_cast<const float*>(obj + 0x25c);
            out[2] = *reinterpret_cast<const float*>(obj + 0x26c);
            out[3] = 1.0f;
            return true;
        }
        return false;
    };

    alignas(16) float pa[4];
    alignas(16) float pb[4];
    if (!fetch_pos(ent_a, pa) || !fetch_pos(ent_b, pb)) {
        return 0u;
    }
    const float dx = pa[0] - pb[0];
    const float dy = pa[1] - pb[1];
    const float dz = pa[2] - pb[2];
    const float dw = pa[3] - pb[3];
    const float dist_sq = dx * dx + dy * dy + dz * dz + dw * dw;
    const float dist = (dist_sq == 0.0f) ? 0.0f : std::sqrt(dist_sq);
    return (max_dist >= dist) ? 1u : 0u;
}

// ============================================================================
// [177] 0x017a70b0 (264 B) — EmevdCond_EntityDist_Eval (vtable 0x532cb70 +0x10)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCond_EntityDist_Eval(void* cond_ptr, void* /*step_arg*/,
                                                       void* /*ev*/) noexcept {
    auto* cond = static_cast<std::uint8_t*>(cond_ptr);
    auto** slot0c8 = GuestPtr<void*>(0x0553b0c8ULL);
    void* mgr = *slot0c8;
    if (!mgr) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b1d1ULL));
        mgr = *slot0c8;
    }
    const std::int32_t ent_a = *reinterpret_cast<const std::int32_t*>(cond + 0x2c);
    const std::int32_t ent_b = *reinterpret_cast<const std::int32_t*>(cond + 0x30);
    const float max_dist     = *reinterpret_cast<const float*>(cond + 0x34);
    const std::uint8_t val =
        NativeOptActive()
            ? GameEngine_EmevdHelper_CheckEntityDist(mgr, ent_a, ent_b, max_dist)
            : ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, std::int32_t, std::int32_t, float)>(
                  0x01314cc0ULL)(mgr, ent_a, ent_b, max_dist);
    ApplyEmevdEdgeCond4(cond, val);
}

// ============================================================================
// [178] 0x012ecdc0 (530 B) — EmevdEvent_Tick (vtable 0x5366810 +0x10)
//
// Primary event tick for all active EMEVD scripts:
//   1. Evaluates condition groups (`GameEngine_EmevdEvent_EvalCondGroups`)
//      with `tl_emevd_tick_cache` armed.
//   2. Checks active wait group `[ev+0x40]` & wait counter `[ev+0x48] <= [ev+0x4c]`.
//      On ~99.8% of active events per frame, returns immediately with zero
//      bytecode execution.
//   3. If a bytecode action fires (`0x17b93a0` / `0x12ef2e0` / `vtbl[+0x30]`),
//      disarms `tl_emevd_tick_cache` BEFORE execution and invalidates it AFTER
//      so flag/entity/region mutations (including Chalice Altar rebinds) can
//      never observe or leave stale cache entries.
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdEvent_Tick(void* ev_ptr, void* step_arg) noexcept {
    auto* ev = static_cast<std::uint8_t*>(ev_ptr);
    const bool opt = NativeOptActive();
    std::uint8_t* const cond_mgr = ev + 0x30;

    if (opt) {
        GameEngine_EmevdEvent_EvalCondGroups(cond_mgr, step_arg, ev);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x012ec380ULL)(cond_mgr, step_arg, ev);
    }

    auto** slot0c0 = GuestPtr<std::uint8_t*>(0x0553b0c0ULL);
    for (;;) {
        std::int32_t status = 1;
        auto* wait_grp = *reinterpret_cast<std::uint8_t**>(ev + 0x40);
        if (wait_grp != nullptr) {
            auto* c = *reinterpret_cast<const std::uint8_t* const*>(wait_grp + 0x10);
            if (*reinterpret_cast<const std::int8_t*>(wait_grp + 0x08) < 0) {
                if (c != nullptr) {
                    status = 0;
                    for (; c != nullptr; c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08)) {
                        const std::uint8_t fl = c[0x18];
                        if ((fl & 1u) != 0u) {
                            if ((fl & 2u) != 0u) {
                                status = 1;
                                break;
                            }
                        } else if ((c[0x10] & 1u) != 0u) {
                            status = 1;
                            break;
                        }
                    }
                }
            } else {
                for (; c != nullptr; c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08)) {
                    const std::uint8_t fl = c[0x18];
                    if ((fl & 1u) != 0u) {
                        if ((fl & 2u) == 0u) {
                            status = 0;
                            break;
                        }
                    } else if ((c[0x10] & 1u) == 0u) {
                        status = 0;
                        break;
                    }
                }
            }
        }

        if (*reinterpret_cast<const std::int32_t*>(ev + 0x48) <=
            *reinterpret_cast<const std::int32_t*>(ev + 0x4c)) {
            status = 2;
        }
        if (status <= 0) [[likely]] {
            return;
        }

        // Event unblocked: disarm per-tick cache BEFORE any bytecode/cleanup runs,
        // and invalidate it on return so subsequent events see 100% live state.
        EmevdTickCache* const saved_tc = tl_emevd_tick_cache;
        if (saved_tc != nullptr) {
            tl_emevd_tick_cache = nullptr;
        }
        auto restore_cache = [&]() noexcept {
            if (saved_tc != nullptr) {
                saved_tc->Invalidate();
                tl_emevd_tick_cache = saved_tc;
            }
        };

        // Find group_id == 0 and count its conditions (`0x12eceb0..0x12ecf13`).
        for (auto* g = *reinterpret_cast<std::uint8_t**>(cond_mgr); g != nullptr;
             g = *reinterpret_cast<std::uint8_t**>(g + 0x18)) {
            if (*reinterpret_cast<const std::int8_t*>(g + 0x08) == 0) {
                std::int32_t last_idx = -1;
                for (auto* c = *reinterpret_cast<const std::uint8_t* const*>(g + 0x10);
                     c != nullptr; c = *reinterpret_cast<const std::uint8_t* const*>(c + 0x08)) {
                    ++last_idx;
                }
                if (last_idx >= 0) {
                    if (status == 1) {
                        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x012ec4a0ULL)(
                            cond_mgr, nullptr, ev);
                        if (ev[0xc8] == 0u) {
                            *reinterpret_cast<std::uint32_t*>(ev + 0x60) = 0x2710u;
                            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x012ee540ULL)(ev);
                        } else {
                            ev[0xc8] = 0u;
                        }
                    }
                    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x012ebff0ULL)(cond_mgr);
                }
                break;
            }
        }

        if (*reinterpret_cast<void**>(ev + 0xa8) == nullptr ||
            *reinterpret_cast<void**>(ev + 0xb0) == nullptr) {
            auto** vt = *reinterpret_cast<void***>(ev);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::int32_t)>(vt[0x30 / 8])(ev, 0);
            restore_cache();
            return;
        }

        auto* mgr0c0 = *slot0c0;
        if (!mgr0c0) [[unlikely]] {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(
                0x020b55b0ULL)(GuestPtr<void>(0x0493b369ULL), 0xb1,
                               GuestPtr<void>(0x0493b3bdULL),
                               GuestPtr<void>(0x0493117dULL));
            mgr0c0 = *slot0c0;
        }
        void* vm = *reinterpret_cast<void**>(mgr0c0 + 0x38);
        if (!vm) {
            restore_cache();
            return;
        }

        const float dt = *reinterpret_cast<const float*>(
            static_cast<const std::uint8_t*>(step_arg) + 0x08);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, float)>(0x017b93a0ULL)(vm, ev, dt);

        std::uint8_t cont = 1u;
        const std::uint8_t ok =
            ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, std::uint8_t*)>(0x012ef2e0ULL)(
                ev + 0x80, &cont);
        *reinterpret_cast<std::int32_t*>(ev + 0x48) = *reinterpret_cast<const std::int32_t*>(ev + 0xa0);
        if (ok == 0u) {
            auto** vt = *reinterpret_cast<void***>(ev);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::int32_t)>(vt[0x30 / 8])(ev, 0);
            restore_cache();
            return;
        }
        restore_cache();
        if (cont == 0u) {
            return;
        }
    }
}

// ============================================================================
// Stage 5 Batch 9 (`05_MoveMapAndWorldChr`) — WorldChrMan_StepActive +
// ChrIns_vtf8 + ChrIns_vte0 + 4 EzWork Character Task Pushers (7 funcs, 6,830 B)
// ============================================================================
namespace {

constexpr std::uintptr_t kVmaEzChrTaskVtbl = 0x05335b60ULL;
constexpr std::uintptr_t kVmaWcmDbgGlobal  = 0x0553e880ULL;
constexpr std::uintptr_t kVmaWcmStatGlobal = 0x05540218ULL;
constexpr std::uintptr_t kVmaWcmHkbGlobal  = 0x055401f8ULL;
constexpr std::uintptr_t kVmaWcm5540210    = 0x05540210ULL;
constexpr std::uintptr_t kVmaWcm5540290    = 0x05540290ULL;
constexpr std::uintptr_t kVmaWcmMtFlag     = 0x05128342ULL;
constexpr std::uintptr_t kVmaTlsTempHeap   = 0x053e4568ULL;

struct WcmChrNode {
    std::uint8_t* chr;   // +0x00
    float dt;            // +0x08
    std::uint32_t pad0c; // +0x0c
    WcmChrNode* next;    // +0x10
};
static_assert(sizeof(WcmChrNode) == 0x18u, "WcmChrNode must match 0x18-byte eboot layout");

struct alignas(16) WcmSortVec {
    float focus_pos[4];  // +0x00 ([rbp-0x80])
    std::uint64_t pad10; // +0x10 ([rbp-0x70] = vector base passed to 0x18eb3b0)
    void** begin;        // +0x18 ([rbp-0x68])
    void** end;          // +0x20 ([rbp-0x60])
    void** cap;          // +0x28 ([rbp-0x58])
    void*  alloc;        // +0x30 ([rbp-0x50])
};
static_assert(offsetof(WcmSortVec, pad10) == 0x10u);
static_assert(offsetof(WcmSortVec, begin) == 0x18u);
static_assert(offsetof(WcmSortVec, end)   == 0x20u);
static_assert(offsetof(WcmSortVec, cap)   == 0x28u);
static_assert(offsetof(WcmSortVec, alloc) == 0x30u);

[[gnu::always_inline]] inline void AssertNonNullWcm(const void* ptr, std::uintptr_t func_str_vma) noexcept {
    if (!ptr) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1, GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(func_str_vma));
    }
}

[[gnu::always_inline]] inline bool IsChrStateReady(const std::uint8_t* chr) noexcept {
    const auto* m18 = *reinterpret_cast<const std::uint8_t* const*>(chr + 0x18);
    const std::uint8_t b20 = m18[0x20];
    if ((b20 & 1u) != 0u) {
        return false;
    }
    if ((b20 & 2u) != 0u) {
        const auto* p30 = *reinterpret_cast<const std::uint8_t* const*>(m18 + 0x30);
        if (!p30 || (p30[0x18] & 1u) == 0u) {
            return false;
        }
    }
    return *reinterpret_cast<const std::int32_t*>(m18 + 0x10) == 4;
}

[[gnu::always_inline]] inline void RecordDormantLodStats(std::uint8_t* chr,
                                                         std::uint8_t* stat_mgr) noexcept {
    if (IsChrStateReady(chr)) {
        auto** vt = *reinterpret_cast<void***>(chr);
        if (reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*)>(vt[0x468 / 8])(chr) != 0u) {
            const std::uint32_t k =
                static_cast<std::uint32_t>(*reinterpret_cast<const std::int32_t*>(chr + 0x160) + 3);
            if (k == 0u) {
                ++(*reinterpret_cast<std::int32_t*>(stat_mgr + 0x60));
            } else if (k == 1u) {
                ++(*reinterpret_cast<std::int32_t*>(stat_mgr + 0x5c));
            } else if (k == 2u) {
                ++(*reinterpret_cast<std::int32_t*>(stat_mgr + 0x58));
            } else if (k == 3u) {
                ++(*reinterpret_cast<std::int32_t*>(stat_mgr + 0x54));
            }
            return;
        }
    }
    ++(*reinterpret_cast<std::int32_t*>(stat_mgr + 0x60));
}

inline void WaitAndReleaseEzComp(void* ez_work_ptr, bool opt) noexcept {
    auto* ez = static_cast<std::uint8_t*>(ez_work_ptr);
    auto** comp_slot = *reinterpret_cast<std::uint8_t***>(ez + 0x10);
    if (!comp_slot) {
        return;
    }
    std::uint8_t* comp = *comp_slot;
    if (!comp) {
        return;
    }
    if (opt) {
        GameEngine_DLBinaryEvent_Wait(comp + 0x10, 0xffffffffu);
    } else {
        auto** ev_vtbl = *reinterpret_cast<void***>(comp + 0x10);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t)>(ev_vtbl[0x18 / 8])(
            comp + 0x10, 0xffffffffu);
    }
    comp_slot = *reinterpret_cast<std::uint8_t***>(ez + 0x10);
    comp = *comp_slot;
    if (!comp) {
        return;
    }
    const std::int32_t prev =
        reinterpret_cast<std::atomic<std::int32_t>*>(comp + 0x08)
            ->fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        auto** c_vtbl = *reinterpret_cast<void***>(comp);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(c_vtbl[0])(comp);
    } else if (prev <= 0) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
            nullptr, 0x3e, GuestPtr<void>(kVmaStrDlRefUnrefErr));
    }
    *comp_slot = nullptr;
}

inline void PushSingleChrTask(void* ez_work_ptr, void* chr, std::uint64_t method_tag) noexcept {
    auto* ez = static_cast<std::uint8_t*>(ez_work_ptr);
    auto** comp_slot = *reinterpret_cast<std::uint8_t***>(ez + 0x10);
    if (*comp_slot == nullptr) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x02032f40ULL)(comp_slot);
    }
    void* alloc = *GuestPtr<void*>(kVmaEzGeneralAllocator);
    auto** a_vtbl = *reinterpret_cast<void***>(alloc);
    auto* task = static_cast<std::uint8_t*>(
        reinterpret_cast<void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t)>(
            a_vtbl[0x58 / 8])(alloc, 0x30u, 8u));
    if (task != nullptr) {
        std::uint8_t* comp = *(*reinterpret_cast<std::uint8_t***>(ez + 0x10));
        *reinterpret_cast<std::uintptr_t*>(task + 0x00) = ResolveVma(kVmaEzChrTaskVtbl);
        *reinterpret_cast<std::uint8_t**>(task + 0x08)  = comp;
        *reinterpret_cast<std::uint32_t*>(task + 0x10)  = 0u;
        if (comp != nullptr) {
            reinterpret_cast<std::atomic<std::int32_t>*>(comp + 0x08)
                ->fetch_add(1, std::memory_order_acq_rel);
            reinterpret_cast<std::atomic<std::int32_t>*>(comp + 0x30)
                ->fetch_add(1, std::memory_order_acq_rel);
        }
        *reinterpret_cast<void**>(task + 0x18)         = chr;
        *reinterpret_cast<std::uint64_t*>(task + 0x20) = method_tag;
        *reinterpret_cast<std::uint64_t*>(task + 0x28) = 0ULL;

        auto* pool = *reinterpret_cast<std::uint8_t**>(ez + 0x08);
        void* q_mtx = pool + 0x30;
        auto** q_vtbl = *reinterpret_cast<void***>(q_mtx);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t)>(q_vtbl[0x18 / 8])(
            q_mtx, 0xffffffffu);
        void* slot = task;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x02032780ULL)(pool + 0x10, &slot);
        q_vtbl = *reinterpret_cast<void***>(q_mtx);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(q_vtbl[0x28 / 8])(q_mtx);
    }
}

// Batched character task submitter (Mode 2):
// Allocates up to `count` 0x30-byte `0x5335b60` task objects outside the queue
// lock, increments `[comp+0x08]` and `[comp+0x30]` ONCE by `+n_ok` (replacing
// `2*N` locked RMWs), and links all `n_ok` queue nodes under ONE `pool+0x30`
// lock (replacing `N` mutex lock/unlock pairs and `N` `0x2032780` calls).
inline void BatchPushChrTasks(void* ez_work_ptr, std::uint8_t* const* chrs, std::size_t count,
                              std::uint64_t method_tag) noexcept {
    if (count == 0u) {
        return;
    }
    auto* ez = static_cast<std::uint8_t*>(ez_work_ptr);
    auto** comp_slot = *reinterpret_cast<std::uint8_t***>(ez + 0x10);
    if (*comp_slot == nullptr) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x02032f40ULL)(comp_slot);
    }
    std::uint8_t* comp = *(*reinterpret_cast<std::uint8_t***>(ez + 0x10));
    void* alloc = *GuestPtr<void*>(kVmaEzGeneralAllocator);
    auto** a_vtbl = *reinterpret_cast<void***>(alloc);
    auto fn_alloc =
        reinterpret_cast<void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t)>(a_vtbl[0x58 / 8]);
    const std::uintptr_t task_vtbl = ResolveVma(kVmaEzChrTaskVtbl);
    auto* pool = *reinterpret_cast<std::uint8_t**>(ez + 0x08);

    constexpr std::size_t kChunkMax = 256u;
    void* tasks[kChunkMax];
    std::size_t offset = 0u;
    while (offset < count) {
        const std::size_t chunk = (count - offset > kChunkMax) ? kChunkMax : (count - offset);
        std::size_t n_ok = 0u;
        for (std::size_t i = 0u; i < chunk; ++i) {
            auto* t = static_cast<std::uint8_t*>(fn_alloc(alloc, 0x30u, 8u));
            if (!t) [[unlikely]] {
                continue;
            }
            *reinterpret_cast<std::uintptr_t*>(t + 0x00) = task_vtbl;
            *reinterpret_cast<std::uint8_t**>(t + 0x08)  = comp;
            *reinterpret_cast<std::uint32_t*>(t + 0x10)  = 0u;
            *reinterpret_cast<void**>(t + 0x18)          = chrs[offset + i];
            *reinterpret_cast<std::uint64_t*>(t + 0x20)  = method_tag;
            *reinterpret_cast<std::uint64_t*>(t + 0x28)  = 0ULL;
            tasks[n_ok++] = t;
        }
        offset += chunk;
        if (n_ok == 0u) {
            continue;
        }
        if (comp != nullptr) {
            const auto add_n = static_cast<std::int32_t>(n_ok);
            reinterpret_cast<std::atomic<std::int32_t>*>(comp + 0x08)
                ->fetch_add(add_n, std::memory_order_acq_rel);
            reinterpret_cast<std::atomic<std::int32_t>*>(comp + 0x30)
                ->fetch_add(add_n, std::memory_order_acq_rel);
        }

        void* q_mtx = pool + 0x30;
        auto** q_vtbl = *reinterpret_cast<void***>(q_mtx);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t)>(q_vtbl[0x18 / 8])(
            q_mtx, 0xffffffffu);
        MaybeInstallEzNodeCache(pool);

        auto* sentinel = *reinterpret_cast<std::uint8_t**>(pool + 0x18);
        std::uint64_t q_size = *reinterpret_cast<const std::uint64_t*>(pool + 0x20);
        void* node_alloc = *reinterpret_cast<void**>(pool + 0x28);
        if (sentinel != nullptr && node_alloc != nullptr &&
            q_size + static_cast<std::uint64_t>(n_ok) < 0xaaaaaaaaaaaaaa9ULL) [[likely]] {
            auto** na_vtbl = *reinterpret_cast<void***>(node_alloc);
            auto fn_na = reinterpret_cast<void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t)>(
                na_vtbl[0x58 / 8]);
            auto* tail = *reinterpret_cast<std::uint8_t**>(sentinel + 0x08);
            std::size_t i = 0u;
            for (; i < n_ok; ++i) {
                auto* node = static_cast<std::uint8_t*>(fn_na(node_alloc, 0x18u, 8u));
                if (!node) [[unlikely]] {
                    break;
                }
                *reinterpret_cast<std::uint8_t**>(node + 0x00) = sentinel;
                *reinterpret_cast<std::uint8_t**>(node + 0x08) = tail;
                *reinterpret_cast<void**>(node + 0x10)         = tasks[i];
                *reinterpret_cast<std::uint8_t**>(tail + 0x00) = node;
                tail = node;
                ++q_size;
            }
            *reinterpret_cast<std::uint8_t**>(sentinel + 0x08) = tail;
            *reinterpret_cast<std::uint64_t*>(pool + 0x20)     = q_size;
            if (i < n_ok) [[unlikely]] {
                auto fn_push = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x02032780ULL);
                for (; i < n_ok; ++i) {
                    void* slot = tasks[i];
                    fn_push(pool + 0x10, &slot);
                }
            }
        } else {
            auto fn_push = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x02032780ULL);
            for (std::size_t i = 0u; i < n_ok; ++i) {
                void* slot = tasks[i];
                fn_push(pool + 0x10, &slot);
            }
        }
        q_vtbl = *reinterpret_cast<void***>(q_mtx);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(q_vtbl[0x28 / 8])(q_mtx);
    }
}

} // namespace

// ============================================================================
// [179] 0x01a64e80 (261 B) — EzWork::PushChrWave1 (`vtbl[+0xd0]`)
// [180] 0x01a65020 (261 B) — EzWork::PushChrWave3 (`vtbl[+0xe8]`)
// [181] 0x01a651c0 (264 B) — EzWork::PushChrLod (`0x018bfb00`)
// [182] 0x01a652d0 (261 B) — EzWork::PushChrDormant (`vtbl[+0x108]`)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EzWork_PushChrWave1(void* ez_work, void* chr) noexcept {
    PushSingleChrTask(ez_work, chr, 0xd1ULL);
}

void PS4_SYSV_ABI GameEngine_EzWork_PushChrWave3(void* ez_work, void* chr) noexcept {
    PushSingleChrTask(ez_work, chr, 0xe9ULL);
}

void PS4_SYSV_ABI GameEngine_EzWork_PushChrLod(void* ez_work, void* chr) noexcept {
    PushSingleChrTask(ez_work, chr, static_cast<std::uint64_t>(ResolveVma(0x018bfb00ULL)));
}

void PS4_SYSV_ABI GameEngine_EzWork_PushChrDormant(void* ez_work, void* chr) noexcept {
    PushSingleChrTask(ez_work, chr, 0x109ULL);
}

// ============================================================================
// [183] 0x018be020 (120 B) — ChrIns::vte0 (pre-Wave3 skeleton/behavior sync)
// ============================================================================
void PS4_SYSV_ABI GameEngine_ChrIns_vte0(void* chr_ptr) noexcept {
    auto* chr = static_cast<std::uint8_t*>(chr_ptr);
    auto* m3b0 = *reinterpret_cast<std::uint8_t**>(chr + 0x3b0);
    auto* m30  = *reinterpret_cast<std::uint8_t**>(m3b0 + 0x30);
    if (!m30 || m30[0x384] == 0u || *reinterpret_cast<void**>(m30 + 0x10) == nullptr) {
        return;
    }
    auto* owner = *reinterpret_cast<std::uint8_t**>(m30 + 0x08);
    auto* o3b0  = *reinterpret_cast<std::uint8_t**>(owner + 0x3b0);
    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01a27810ULL)(
        *reinterpret_cast<void**>(o3b0 + 0x18));

    auto* r14 = *reinterpret_cast<std::uint8_t**>(m30 + 0x28);
    if ((r14[0x0c] & 1u) != 0u) {
        std::int32_t expected = 0;
        if (reinterpret_cast<std::atomic<std::int32_t>*>(r14 + 0x10)
                ->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01d3c500ULL)(r14);
        }
    }
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01df0c60ULL)(
        *reinterpret_cast<void**>(m30 + 0x10), r14 + 0x38);
}

// ============================================================================
// [184] 0x018bf460 (763 B) — ChrIns::vtf8 (post-Wave3 physics/SpEffect/cull)
// ============================================================================
void PS4_SYSV_ABI GameEngine_ChrIns_vtf8(void* chr_ptr) noexcept {
    auto* r15 = static_cast<std::uint8_t*>(chr_ptr);
    const bool sample = g_s5_xray.wcm_sample_active;
    const float dt = *reinterpret_cast<const float*>(r15 + 0xe0);

    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    auto* m3b0 = *reinterpret_cast<std::uint8_t**>(r15 + 0x3b0);
    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01a4d0a0ULL)(*reinterpret_cast<void**>(m3b0 + 0x68));
    const std::uint64_t t1 = sample ? NowNs() : 0ULL;

    GameEngine_ChrRagdollCtrl_Update(*reinterpret_cast<void**>(r15 + 0x58), dt);
    const std::uint64_t t2 = sample ? NowNs() : 0ULL;

    struct SpEffectCtx {
        void* chr;
        void* fld50;
        void* fld48;
        void* self_if_ok;
    };
    SpEffectCtx ctx{};
    ctx.chr   = r15;
    ctx.fld50 = *reinterpret_cast<void**>(r15 + 0x50);
    ctx.fld48 = *reinterpret_cast<void**>(r15 + 0x48);
    {
        auto** vt = *reinterpret_cast<void***>(r15);
        const std::uint8_t ok =
            reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*)>(vt[0x1a8 / 8])(r15);
        ctx.self_if_ok = (ok != 0u) ? static_cast<void*>(r15) : nullptr;
    }

    auto** sp_mgr_vt = *reinterpret_cast<void***>(r15 + 0x2a0);
    if (reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*, void*)>(sp_mgr_vt[0])(
            r15 + 0x2a0, &ctx) != 0u) {
        auto* list = *reinterpret_cast<std::uint8_t**>(r15 + 0x2a8);
        *reinterpret_cast<std::uint8_t**>(r15 + 0x2a8) = nullptr;
        while (list != nullptr) {
            std::uint8_t* cur  = list;
            std::uint8_t* next = *reinterpret_cast<std::uint8_t**>(cur + 0x10);
            if ((cur[0x0d] & 0x40u) == 0u) {
                list = next;
            } else {
                auto** cv = *reinterpret_cast<void***>(cur);
                auto* spawned = static_cast<std::uint8_t*>(
                    reinterpret_cast<void* (PS4_SYSV_ABI*)(void*, void*, float)>(cv[0x20 / 8])(
                        cur, &ctx, dt));
                if (spawned == nullptr) {
                    list = next;
                } else {
                    std::uint8_t* c = spawned;
                    for (;;) {
                        c[0x0d] |= 0x40u;
                        auto* cn = *reinterpret_cast<std::uint8_t**>(c + 0x10);
                        if (cn == nullptr) {
                            *reinterpret_cast<std::uint8_t**>(c + 0x10) = next;
                            break;
                        }
                        c = cn;
                    }
                    list = spawned;
                }
            }
            if ((cur[0x0d] & 0x40u) == 0u) {
                void* alloc = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x0207b720ULL)(cur);
                auto** cv = *reinterpret_cast<void***>(cur);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(cv[0])(cur);
                auto** av = *reinterpret_cast<void***>(alloc);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>(av[0x70 / 8])(alloc, cur);
            } else {
                *reinterpret_cast<std::uint8_t**>(cur + 0x10) =
                    *reinterpret_cast<std::uint8_t**>(r15 + 0x2a8);
                *reinterpret_cast<std::uint8_t**>(r15 + 0x2a8) = cur;
                cur[0x0d] |= 0x40u;
            }
        }
    }
    const std::uint64_t t3 = sample ? NowNs() : 0ULL;

    if (auto* p50 = *reinterpret_cast<std::uint8_t**>(r15 + 0x50); p50 != nullptr) {
        *reinterpret_cast<std::uint64_t*>(p50 + 0x68) = 0ULL;
    }

    std::uint32_t f1e1 = 0u;
    std::memcpy(&f1e1, r15 + 0x1e1, sizeof(f1e1));
    bool set_bit24 = false;
    if ((f1e1 & 0x80000u) == 0u) {
        auto* c3b0 = *reinterpret_cast<std::uint8_t**>(r15 + 0x3b0);
        auto* c68  = *reinterpret_cast<std::uint8_t**>(c3b0 + 0x68);
        if (c68[0x321] != 0u && c68[0x1b8] == 0u) {
            auto* c78 = *reinterpret_cast<std::uint8_t**>(c3b0 + 0x78);
            auto* own = *reinterpret_cast<std::uint8_t**>(c78 + 0x08);
            auto** ov = *reinterpret_cast<void***>(own);
            bool pass_owner = false;
            const bool is_a8 =
                reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*)>(ov[0x1a8 / 8])(own) != 0u;
            bool is_c0 = false;
            if (is_a8) {
                own = *reinterpret_cast<std::uint8_t**>(c78 + 0x08);
                ov  = *reinterpret_cast<void***>(own);
                is_c0 = reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*)>(
                            ov[0x1c0 / 8])(own) != 0u;
            }
            if (!is_a8 || is_c0) {
                auto* o  = *reinterpret_cast<std::uint8_t**>(c78 + 0x08);
                auto* o58 = *reinterpret_cast<std::uint8_t**>(o + 0x58);
                auto* o38 = *reinterpret_cast<std::uint8_t**>(o58 + 0x38);
                pass_owner = (o38[0x60] == 0xffu);
            } else {
                auto* o  = *reinterpret_cast<std::uint8_t**>(c78 + 0x08);
                auto* o3b0 = *reinterpret_cast<std::uint8_t**>(o + 0x3b0);
                auto* o58  = *reinterpret_cast<std::uint8_t**>(o3b0 + 0x58);
                auto* o28  = *reinterpret_cast<std::uint32_t**>(o58 + 0x28);
                pass_owner = (o28 == nullptr || *o28 != 1u);
            }
            if (pass_owner) {
                auto* rbx = *reinterpret_cast<std::uint8_t**>(
                    (*reinterpret_cast<std::uint8_t**>(
                         (*reinterpret_cast<std::uint8_t**>(r15 + 0x3b0)) + 0x68)) + 0xa8);
                if (rbx != nullptr) {
                    auto** rv = *reinterpret_cast<void***>(rbx);
                    if (reinterpret_cast<std::int32_t (PS4_SYSV_ABI*)(void*)>(
                            rv[0x18 / 8])(rbx) == 0) {
                        auto* p20 = *reinterpret_cast<std::uint8_t**>(rbx + 0x20);
                        if (p20 == nullptr) {
                            set_bit24 = true;
                        } else {
                            auto* p18 = *reinterpret_cast<std::uint8_t**>(rbx + 0x18);
                            const std::uint32_t ver =
                                **reinterpret_cast<const std::uint32_t* const*>(p18 + 0x88);
                            std::uint8_t b = 0u;
                            if (ver >= 3u) {
                                auto* pb8 = *reinterpret_cast<std::uint8_t**>(p20 + 0xb8);
                                b = static_cast<std::uint8_t>((pb8[0x0a] >> 1u) & 1u);
                            } else {
                                auto* p70 = *reinterpret_cast<std::uint8_t**>(p20 + 0x70);
                                b = p70[0x27];
                            }
                            set_bit24 = (b == 0u);
                        }
                    }
                }
            }
        }
    }
    // Bit 24 of 5-byte bitfield at `[r15+0x1e1..0x1e5]` is bit 0 of `r15[0x1e4]`.
    if (set_bit24) {
        r15[0x1e4] |= 0x01u;
    } else {
        r15[0x1e4] &= static_cast<std::uint8_t>(~0x01u);
    }

    if (sample) {
        const std::uint64_t t4 = NowNs();
        g_s5_xray.wcm_vtf8_1a4d_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        g_s5_xray.wcm_vtf8_1515_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
        g_s5_xray.wcm_vtf8_speff_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
        g_s5_xray.wcm_vtf8_tail_ns.fetch_add(t4 - t3, std::memory_order_relaxed);
    }
}

// ============================================================================
// [185] 0x019173b0 (4,900 B) — WorldChrMan::StepActive
//
// Core per-frame character scheduler (~67-72% of `1b. MoveMapStep`):
//   1. Allocates per-set `WcmChrNode` arrays and classifies every character
//      into Active (`+0x61c0`), LOD (`+0x61d0`), or Dormant (`+0x61e0`) lists.
//   2. Sorts active characters by distance from focus (`0x0191d7a0`).
//   3. Wave 1: Active `vtbl[+0xc8]` + `EzWork` push (`0xd1`) + `Kick1` + `Wait1`
//      + `vtbl[+0xd8]`.
//   4. Wave 2 Push: `0x01a653e0` + LOD (`0x018bfb00`) + Dormant (`0x109`) pushed
//      to run concurrently on `CSChrThread` during `HkbWorld_StepMultithreaded`.
//   5. Havok Behavior (`GameEngine_HkbWorld_StepMultithreaded` + `0x420880` +
//      `0x1dddcb0`) + `Wait2`.
//   6. Wave 3: Active `vtbl[+0xe0]` (`ChrIns_vte0`) + `EzWork` push (`0xe9`) +
//      `Kick4` + `Wait3`.
//   7. Async tail kick (`0x01a655c0` + async `FlushAndWake`).
//   8. Post-steps: Active `vtbl[+0xf8]` (`ChrIns_vtf8`), LOD/Dormant `vtbl[+0x110]`.
//
// Mode 2 optimizations (100% logic/order parity):
//   - Direct `DLTaskWorkerPool_FlushAndWakeImpl(pool, /*sync_help=*/true)` on
//     `Kick1` & `Kick4` (fixes X-Ray stub return-address bypass so MOMainThread
//     actually helps drain Wave 1 & Wave 3 instead of idling in `Wait1`/`Wait3`!).
//   - `BatchPushChrTasks` for Wave 1, Wave 3, LOD, and Dormant (~200 fewer
//     queue mutex locks + ~400 fewer atomic `lock inc`s per frame!).
//   - Eliminates 31 redundant `0x553e880` null-assert reloads per frame.
//   - Direct native calls to `HkbWorld_StepMultithreaded`, `DLBinaryEvent_Wait`,
//     `ChrIns_vte0`, and `ChrIns_vtf8`.
// ============================================================================
void PS4_SYSV_ABI GameEngine_WorldChrMan_StepActive(void* wcm_ptr, float dt) noexcept {
    if (bbcoop_active()) [[unlikely]] {
        bbcoop_on_wcm_step_active(reinterpret_cast<std::uintptr_t>(wcm_ptr));
    }
    auto* self = static_cast<std::uint8_t*>(wcm_ptr);
    const bool opt = NativeOptActive();
    const bool sample =
        DeepXRayEnabled() &&
        ((g_s5_xray.wcm_calls.fetch_add(1ULL, std::memory_order_relaxed) & 63ULL) == 0ULL);
    g_s5_xray.wcm_sample_active = sample;

    const std::uint64_t t_build0 = sample ? NowNs() : 0ULL;

    self[0x5fc4] = 0u;
    const std::int32_t set_count = *reinterpret_cast<const std::int32_t*>(self + 0x278);
    if (set_count > 0) {
        using AllocAlignedFn = void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t);
        for (std::int32_t i = 0; i < set_count; ++i) {
            auto* set = *reinterpret_cast<std::uint8_t**>(self + 0x280 + static_cast<std::size_t>(i) * 0x18u);
            const std::int32_t n = *reinterpret_cast<const std::int32_t*>(set);
            auto** dst_slot = reinterpret_cast<void**>(self + 0x5fd0 + static_cast<std::size_t>(i) * 8u);
            if (n > 0) {
                const std::size_t bytes =
                    static_cast<std::size_t>(static_cast<std::int64_t>(n * 0x18));
                void* a1 = *GuestPtr<void*>(0x05540428ULL);
                auto** vt1 = *reinterpret_cast<void***>(a1);
                void* p = reinterpret_cast<AllocAlignedFn>(vt1[0x58 / 8])(a1, bytes, 8u);
                *dst_slot = p;
                if (!p) [[unlikely]] {
                    void* a2 = *GuestPtr<void*>(0x05540408ULL);
                    auto** vt2 = *reinterpret_cast<void***>(a2);
                    p = reinterpret_cast<AllocAlignedFn>(vt2[0x58 / 8])(a2, bytes, 8u);
                    *dst_slot = p;
                }
                std::memset(p, 0, bytes);
            } else {
                *dst_slot = nullptr;
            }
        }
    }

    auto** dbg_slot = GuestPtr<std::uint8_t*>(kVmaWcmDbgGlobal);
    std::uint8_t* dbg = *dbg_slot;
    AssertNonNullWcm(dbg, 0x04935c4aULL);
    dbg = *dbg_slot;

    auto* focus_chr = *reinterpret_cast<std::uint8_t**>(dbg + 0x108);
    if (!focus_chr) {
        focus_chr = *reinterpret_cast<std::uint8_t**>(self + 0x60);
    }
    const auto* focus_p58  = *reinterpret_cast<const std::uint8_t* const*>(focus_chr + 0x58);
    const auto* focus_p08  = *reinterpret_cast<const std::uint8_t* const*>(focus_p58 + 0x08);
    const auto* focus_p3b0 = *reinterpret_cast<const std::uint8_t* const*>(focus_p08 + 0x3b0);
    const auto* focus_p68  = *reinterpret_cast<const std::uint8_t* const*>(focus_p3b0 + 0x68);

    WcmSortVec sort_vec{};
    std::memcpy(sort_vec.focus_pos, focus_p68 + 0x1e0, 16u);

    auto** tls_slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsTempHeap);
    std::uint8_t* tls_heap = *tls_slot;
    if (!tls_heap) [[unlikely]] {
        ResolveFn<void (PS4_SYSV_ABI*)()>(0x0207d250ULL)();
        tls_heap = *tls_slot;
    }
    std::uint8_t* scratch_alloc = tls_heap + 0x28;
    {
        std::uint64_t alloc_flags = 0ULL;
        auto** sa_vtbl = *reinterpret_cast<void***>(scratch_alloc);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::uint32_t)>(sa_vtbl[0x20 / 8])(
            &alloc_flags, scratch_alloc, 0u);
        if ((alloc_flags & 0x20u) == 0u) [[unlikely]] {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
                nullptr, 0x3e, GuestPtr<void>(0x04737dc0ULL));
        }
    }
    sort_vec.begin = nullptr;
    sort_vec.end   = nullptr;
    sort_vec.cap   = nullptr;
    sort_vec.alloc = scratch_alloc;

    auto** g290_slot = GuestPtr<std::uint8_t*>(kVmaWcm5540290);
    std::uint8_t* g290 = *g290_slot;
    AssertNonNullWcm(g290, 0x0493a906ULL);
    g290 = *g290_slot;

    auto** stat_slot = GuestPtr<std::uint8_t*>(kVmaWcmStatGlobal);
    auto fn_push_sort = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x018eb3b0ULL);
    auto fn_18ccc50   = ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t)>(0x018ccc50ULL);

    auto*& active_head = *reinterpret_cast<WcmChrNode**>(self + 0x61c0);
    auto*& active_tail = *reinterpret_cast<WcmChrNode**>(self + 0x61c8);
    auto*& lod_head    = *reinterpret_cast<WcmChrNode**>(self + 0x61d0);
    auto*& lod_tail    = *reinterpret_cast<WcmChrNode**>(self + 0x61d8);
    auto*& dorm_head   = *reinterpret_cast<WcmChrNode**>(self + 0x61e0);
    auto*& dorm_tail   = *reinterpret_cast<WcmChrNode**>(self + 0x61e8);

    std::uint64_t n_act = 0ULL;
    std::uint64_t n_lod = 0ULL;
    std::uint64_t n_dorm = 0ULL;

    if (set_count > 0) {
        const std::uint64_t param_count =
            (*reinterpret_cast<const std::uint64_t*>(g290 + 0x100) -
             *reinterpret_cast<const std::uint64_t*>(g290 + 0xf8)) >> 5u;
        const bool low_params = (static_cast<std::int32_t>(param_count) < 2);
        const std::int32_t vt128_limit = *reinterpret_cast<const std::int32_t*>(self + 0x90);
        const std::uint32_t frame_tick = *reinterpret_cast<const std::uint32_t*>(self + 0xa68);

        for (std::int32_t set_idx = 0; set_idx < set_count; ++set_idx) {
            auto* set = *reinterpret_cast<std::uint8_t**>(
                self + 0x280 + static_cast<std::size_t>(set_idx) * 0x18u);
            const std::int32_t n_chr = *reinterpret_cast<const std::int32_t*>(set);
            if (n_chr <= 0) {
                continue;
            }
            auto* node = *reinterpret_cast<WcmChrNode**>(
                self + 0x5fd0 + static_cast<std::size_t>(set_idx) * 8u);
            for (std::int32_t j = 0; j < n_chr; ++j, ++node) {
                if (j >= *reinterpret_cast<const std::int32_t*>(set)) {
                    break;
                }
                auto* chr_arr = *reinterpret_cast<std::uint8_t**>(set + 0x08);
                auto* chr = *reinterpret_cast<std::uint8_t**>(
                    chr_arr + static_cast<std::int64_t>(j) * 0x38);
                if (!chr) {
                    continue;
                }

                if (set_idx < vt128_limit) {
                    const auto* m18 = *reinterpret_cast<const std::uint8_t* const*>(chr + 0x18);
                    bool flag = false;
                    if (const auto* p30 = *reinterpret_cast<const std::uint8_t* const*>(m18 + 0x30);
                        p30 != nullptr && (p30[0x18] & 1u) != 0u) {
                        flag = true;
                    } else if ((m18[0x20] & 2u) != 0u) {
                        flag = true;
                    } else {
                        const auto* c3b0 = *reinterpret_cast<const std::uint8_t* const*>(chr + 0x3b0);
                        const auto* c08  = *reinterpret_cast<const std::uint8_t* const*>(c3b0 + 0x08);
                        flag = ((c08[0x1ac] & 1u) != 0u);
                    }
                    auto** vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t)>(vt[0x128 / 8])(
                        chr, static_cast<std::uint32_t>(flag || low_params));
                }

                node->chr = chr;
                node->dt  = dt;

                bool dormant = !IsChrStateReady(chr);
                const std::int32_t lod_div = *reinterpret_cast<const std::int32_t*>(chr + 0xe4);
                if (!dormant) {
                    if (lod_div < 0) {
                        dormant = true;
                    } else {
                        const auto* c3b0 = *reinterpret_cast<const std::uint8_t* const*>(chr + 0x3b0);
                        const auto* c20  = *reinterpret_cast<const std::uint8_t* const*>(c3b0 + 0x20);
                        if ((c20[0x201] & 4u) != 0u) {
                            dormant = true;
                        }
                    }
                }

                if (dormant) {
                    if (!dorm_head) dorm_head = node;
                    if (dorm_tail) dorm_tail->next = node;
                    dorm_tail = node;
                    ++n_dorm;
                    fn_18ccc50(chr, -2);
                    std::uint8_t* stat = *stat_slot;
                    if (!opt) {
                        AssertNonNullWcm(stat, 0x04935c67ULL);
                        stat = *stat_slot;
                    }
                    RecordDormantLodStats(chr, stat);
                } else if (lod_div == 0) {
                    if (!opt) {
                        dbg = *dbg_slot;
                        AssertNonNullWcm(dbg, 0x04935c4aULL);
                        dbg = *dbg_slot;
                    }
                    ++(*reinterpret_cast<std::int32_t*>(dbg + 0x14));
                    auto** vt = *reinterpret_cast<void***>(chr);
                    const bool is_player =
                        reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*)>(vt[0x1b8 / 8])(chr) != 0u;
                    if (is_player) {
                        node->next = active_head;
                        active_head = node;
                        if (!active_tail) active_tail = node;
                    } else {
                        if (!active_head) active_head = node;
                        if (active_tail) active_tail->next = node;
                        active_tail = node;
                    }
                    ++n_act;
                    const auto* c3b0 = *reinterpret_cast<const std::uint8_t* const*>(chr + 0x3b0);
                    const auto* c68  = *reinterpret_cast<const std::uint8_t* const*>(c3b0 + 0x68);
                    self[0x5fc4] |= (c68[0x380] & 1u);
                    if (self[0x5fc5] != 0u) {
                        chr[0x29d] = 1u;
                        chr[0x29e] = self[0x5fc6];
                    }
                    void* chr_tmp = chr;
                    fn_push_sort(&sort_vec.pad10, &chr_tmp);
                } else {
                    const std::int32_t rem_j = j % lod_div;
                    const std::uint32_t rem_f = frame_tick % static_cast<std::uint32_t>(lod_div);
                    if (static_cast<std::uint32_t>(rem_j) == rem_f) {
                        node->dt = static_cast<float>(lod_div) * dt;
                        if (!active_head) active_head = node;
                        if (active_tail) active_tail->next = node;
                        active_tail = node;
                        ++n_act;
                        const auto* c3b0 = *reinterpret_cast<const std::uint8_t* const*>(chr + 0x3b0);
                        const auto* c68  = *reinterpret_cast<const std::uint8_t* const*>(c3b0 + 0x68);
                        self[0x5fc4] |= (c68[0x380] & 1u);
                        void* chr_tmp = chr;
                        fn_push_sort(&sort_vec.pad10, &chr_tmp);
                    } else {
                        if (!lod_head) lod_head = node;
                        if (lod_tail) lod_tail->next = node;
                        lod_tail = node;
                        ++n_lod;
                        std::int32_t arg_esi = -3;
                        if (IsChrStateReady(chr) && static_cast<std::uint32_t>(lod_div) <= 0x1eu &&
                            ((0x40000025u >> static_cast<std::uint32_t>(lod_div)) & 1u) != 0u) {
                            arg_esi = -2;
                        }
                        fn_18ccc50(chr, arg_esi);
                        std::uint8_t* stat = *stat_slot;
                        if (!opt) {
                            AssertNonNullWcm(stat, 0x04935c67ULL);
                            stat = *stat_slot;
                        }
                        RecordDormantLodStats(chr, stat);
                    }
                    if (!opt) {
                        dbg = *dbg_slot;
                        AssertNonNullWcm(dbg, 0x04935c4aULL);
                        dbg = *dbg_slot;
                    }
                    if (lod_div == 5) {
                        ++(*reinterpret_cast<std::int32_t*>(dbg + 0x1c));
                    } else if (lod_div == 2) {
                        ++(*reinterpret_cast<std::int32_t*>(dbg + 0x18));
                    } else {
                        ++(*reinterpret_cast<std::int32_t*>(dbg + 0x20));
                    }
                }
            }
        }
    }

    const std::uint64_t t_sort0 = sample ? NowNs() : 0ULL;
    void** saved_begin = sort_vec.begin;
    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0191d7a0ULL)(&sort_vec);
    if (saved_begin != nullptr) {
        auto** av = *reinterpret_cast<void***>(sort_vec.alloc);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>(av[0x70 / 8])(
            sort_vec.alloc, saved_begin);
        sort_vec.begin = nullptr;
        sort_vec.end   = nullptr;
        sort_vec.cap   = nullptr;
    }
    self[0x5fc5] = 0u;
    self[0x5fc6] = 0u;
    const std::uint64_t t_wait0 = sample ? NowNs() : 0ULL;

    const auto* mt_flag = GuestPtr<const std::uint8_t>(kVmaWcmMtFlag);
    auto* ez_work = *reinterpret_cast<std::uint8_t**>(self + 0xa58);

    // Wait0: drain previous frame's async tail task (`0x1a655c0`).
    if (*mt_flag != 0u) {
        WaitAndReleaseEzComp(ez_work, opt);
    }
    const std::uint64_t t_w1_pre0 = sample ? NowNs() : 0ULL;

    // Wave 1: Active `vtbl[+0xc8]` + push (`0xd1`) + `Kick1` + `Wait1` + `vtbl[+0xd8]`.
    WcmChrNode* act_head_w1 = *reinterpret_cast<WcmChrNode**>(self + 0x61c0);
    if (act_head_w1 != nullptr) {
        if (opt && *mt_flag != 0u) {
            std::uint8_t* batch[128];
            std::size_t batch_n = 0u;
            for (WcmChrNode* n = act_head_w1; n != nullptr; n = n->next) {
                std::uint8_t* chr = n->chr;
                if (!chr) continue;
                auto** vt = *reinterpret_cast<void***>(chr);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*, float)>(vt[0xc8 / 8])(chr, n->dt);
                batch[batch_n++] = chr;
                if (batch_n == 128u) [[unlikely]] {
                    BatchPushChrTasks(ez_work, batch, batch_n, 0xd1ULL);
                    batch_n = 0u;
                }
            }
            if (batch_n != 0u) {
                BatchPushChrTasks(ez_work, batch, batch_n, 0xd1ULL);
            }
        } else {
            for (WcmChrNode* n = act_head_w1; n != nullptr; n = n->next) {
                std::uint8_t* chr = n->chr;
                if (!chr) continue;
                auto** vt = *reinterpret_cast<void***>(chr);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*, float)>(vt[0xc8 / 8])(chr, n->dt);
                if (*mt_flag == 0u) {
                    vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0xd0 / 8])(chr);
                } else {
                    PushSingleChrTask(ez_work, chr, 0xd1ULL);
                }
            }
        }
    }
    const std::uint64_t t_w1_kick0 = sample ? NowNs() : 0ULL;

    DlPoolFlushTrace w1_tr{};
    std::uint64_t t_w1_wait0 = t_w1_kick0;
    if (*mt_flag != 0u) {
        void* pool = *reinterpret_cast<void**>(ez_work + 0x08);
        if (opt) {
            DLTaskWorkerPool_FlushAndWakeImpl(pool, /*sync_help=*/true, sample ? &w1_tr : nullptr);
        } else {
            DLTaskWorkerPool_FlushAndWakeImpl(pool, /*sync_help=*/false, sample ? &w1_tr : nullptr);
        }
        t_w1_wait0 = sample ? NowNs() : 0ULL;
        WaitAndReleaseEzComp(ez_work, opt);
    }
    const std::uint64_t t_w1_post0 = sample ? NowNs() : 0ULL;

    for (WcmChrNode* n = act_head_w1; n != nullptr; n = n->next) {
        std::uint8_t* chr = n->chr;
        if (!chr) continue;
        auto** vt = *reinterpret_cast<void***>(chr);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0xd8 / 8])(chr);
    }
    const std::uint64_t t_p2_0 = sample ? NowNs() : 0ULL;

    // Wave 2 Push (MT path): `0x1a653e0` + LOD + Dormant pushed for background
    // execution on `CSChrThread` while `HkbWorld_StepMultithreaded` runs.
    if (*mt_flag != 0u) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01a653e0ULL)(ez_work);
        const std::uint64_t lod_tag = static_cast<std::uint64_t>(ResolveVma(0x018bfb00ULL));

        if (WcmChrNode* lh = *reinterpret_cast<WcmChrNode**>(self + 0x61d0); lh != nullptr) {
            if (opt) {
                std::uint8_t* batch[128];
                std::size_t batch_n = 0u;
                for (WcmChrNode* n = lh; n != nullptr; n = n->next) {
                    std::uint8_t* chr = n->chr;
                    if (!chr) continue;
                    auto** vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t, float)>(
                        vt[0x100 / 8])(chr, 0u, n->dt);
                    batch[batch_n++] = chr;
                    if (batch_n == 128u) [[unlikely]] {
                        BatchPushChrTasks(ez_work, batch, batch_n, lod_tag);
                        batch_n = 0u;
                    }
                }
                if (batch_n != 0u) {
                    BatchPushChrTasks(ez_work, batch, batch_n, lod_tag);
                }
            } else {
                for (WcmChrNode* n = lh; n != nullptr; n = n->next) {
                    std::uint8_t* chr = n->chr;
                    if (!chr) continue;
                    auto** vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t, float)>(
                        vt[0x100 / 8])(chr, 0u, n->dt);
                    if (*mt_flag == 0u) {
                        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x01515630ULL)(
                            *reinterpret_cast<void**>(chr + 0x58),
                            *reinterpret_cast<const float*>(chr + 0xe0));
                    } else {
                        PushSingleChrTask(ez_work, chr, lod_tag);
                    }
                }
            }
        }

        if (WcmChrNode* dh = *reinterpret_cast<WcmChrNode**>(self + 0x61e0); dh != nullptr) {
            if (opt) {
                std::uint8_t* batch[256];
                std::size_t batch_n = 0u;
                for (WcmChrNode* n = dh; n != nullptr; n = n->next) {
                    std::uint8_t* chr = n->chr;
                    if (!chr) continue;
                    auto** vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t, float)>(
                        vt[0x100 / 8])(chr, 0u, n->dt);
                    batch[batch_n++] = chr;
                    if (batch_n == 256u) [[unlikely]] {
                        BatchPushChrTasks(ez_work, batch, batch_n, 0x109ULL);
                        batch_n = 0u;
                    }
                }
                if (batch_n != 0u) {
                    BatchPushChrTasks(ez_work, batch, batch_n, 0x109ULL);
                }
            } else {
                for (WcmChrNode* n = dh; n != nullptr; n = n->next) {
                    std::uint8_t* chr = n->chr;
                    if (!chr) continue;
                    auto** vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t, float)>(
                        vt[0x100 / 8])(chr, 0u, n->dt);
                    if (*mt_flag == 0u) {
                        vt = *reinterpret_cast<void***>(chr);
                        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0x108 / 8])(chr);
                    } else {
                        PushSingleChrTask(ez_work, chr, 0x109ULL);
                    }
                }
            }
        }
    }
    const std::uint64_t t_hkb0 = sample ? NowNs() : 0ULL;

    // Havok Behavior step + `0x420880` + `0x1dddcb0`
    if (!opt) {
        AssertNonNullWcm(*GuestPtr<void*>(kVmaWcm5540210), 0x0493ad50ULL);
    }
    auto** hkb_slot = GuestPtr<std::uint8_t*>(kVmaWcmHkbGlobal);
    std::uint8_t* hkb = *hkb_slot;
    AssertNonNullWcm(hkb, 0x04935c22ULL);
    hkb = *hkb_slot;

    const float hkb_dt = BbCheats::IsWorldFreezeAbLive() ? 0.0f : dt;
    if (auto* p8 = *reinterpret_cast<void***>(hkb + 0x08); p8 != nullptr) {
        void* hkb_world = *p8;
        if (hkb[0x58] != 0u) {
            void* jq   = *reinterpret_cast<void**>(hkb + 0x10);
            void* pool = *reinterpret_cast<void**>(hkb + 0x20);
            if (opt) {
                GameEngine_HkbWorld_StepMultithreaded(hkb_world, jq, pool, hkb_dt);
            } else {
                ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, float)>(0x0094c490ULL)(
                    hkb_world, jq, pool, hkb_dt);
            }
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, float)>(0x0094c160ULL)(
                hkb_world, nullptr, nullptr, hkb_dt);
        }
    }

    struct StepArgObj {
        std::uintptr_t vtbl;
        float dt_val;
        std::uint32_t pad;
    };
    StepArgObj step_obj{ResolveVma(0x052efd30ULL) + 0x10u, hkb_dt, 0u};
    hkb = *hkb_slot;
    if (!opt) {
        AssertNonNullWcm(*GuestPtr<void*>(kVmaWcm5540210), 0x0493ad50ULL);
        AssertNonNullWcm(hkb, 0x04935c22ULL);
        hkb = *hkb_slot;
    }
    if (hkb[0x58] != 0u) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t)>(0x00420880ULL)(
            *reinterpret_cast<void**>(hkb + 0x10), 1);
        void* pool20 = *reinterpret_cast<void**>(hkb + 0x20);
        auto** pv = *reinterpret_cast<void***>(pool20);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(pv[0x40 / 8])(pool20);
    }
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01dddcb0ULL)(
        *reinterpret_cast<void**>(hkb + 0x40), &step_obj);

    const std::uint64_t t_wait2_0 = sample ? NowNs() : 0ULL;

    // Wait2: wait for Wave 2 (`0x1a653e0` + LOD + Dormant) completion.
    WcmChrNode* act_head_w3 = *reinterpret_cast<WcmChrNode**>(self + 0x61c0);
    if (*mt_flag != 0u) {
        WaitAndReleaseEzComp(ez_work, opt);
    }
    const std::uint64_t t_w3_pre0 = sample ? NowNs() : 0ULL;

    // Wave 3: Active `vtbl[+0xe0]` (`ChrIns_vte0`) + push (`0xe9`) + `Kick4` + `Wait3`.
    const auto vte0_addr = reinterpret_cast<void*>(ResolveVma(0x018be020ULL));
    if (act_head_w3 != nullptr) {
        if (opt && *mt_flag != 0u) {
            std::uint8_t* batch[128];
            std::size_t batch_n = 0u;
            for (WcmChrNode* n = act_head_w3; n != nullptr; n = n->next) {
                std::uint8_t* chr = n->chr;
                if (!chr) continue;
                auto** vt = *reinterpret_cast<void***>(chr);
                void* fn = vt[0xe0 / 8];
                if (fn == vte0_addr) [[likely]] {
                    GameEngine_ChrIns_vte0(chr);
                } else {
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(fn)(chr);
                }
                batch[batch_n++] = chr;
                if (batch_n == 128u) [[unlikely]] {
                    BatchPushChrTasks(ez_work, batch, batch_n, 0xe9ULL);
                    batch_n = 0u;
                }
            }
            if (batch_n != 0u) {
                BatchPushChrTasks(ez_work, batch, batch_n, 0xe9ULL);
            }
        } else {
            for (WcmChrNode* n = act_head_w3; n != nullptr; n = n->next) {
                std::uint8_t* chr = n->chr;
                if (!chr) continue;
                auto** vt = *reinterpret_cast<void***>(chr);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0xe0 / 8])(chr);
                if (*mt_flag == 0u) {
                    vt = *reinterpret_cast<void***>(chr);
                    reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0xe8 / 8])(chr);
                } else {
                    PushSingleChrTask(ez_work, chr, 0xe9ULL);
                }
            }
        }
    }
    const std::uint64_t t_w3_kick0 = sample ? NowNs() : 0ULL;

    DlPoolFlushTrace w3_tr{};
    std::uint64_t t_w3_wait0 = t_w3_kick0;
    if (*mt_flag != 0u) {
        void* pool = *reinterpret_cast<void**>(ez_work + 0x08);
        if (opt) {
            DLTaskWorkerPool_FlushAndWakeImpl(pool, /*sync_help=*/true, sample ? &w3_tr : nullptr);
        } else {
            DLTaskWorkerPool_FlushAndWakeImpl(pool, /*sync_help=*/false, sample ? &w3_tr : nullptr);
        }
        t_w3_wait0 = sample ? NowNs() : 0ULL;
        WaitAndReleaseEzComp(ez_work, opt);
    }
    const std::uint64_t t_tail_kick0 = sample ? NowNs() : 0ULL;

    // Async tail task (`0x1a655c0`) + non-sync `FlushAndWake` (drained by next frame's `Wait0`).
    if (*mt_flag != 0u) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01a655c0ULL)(ez_work);
        void* pool = *reinterpret_cast<void**>(ez_work + 0x08);
        DLTaskWorkerPool_FlushAndWakeImpl(pool, /*sync_help=*/false);
    } else {
        // Single-threaded fallback for LOD & Dormant (`0x191849e..0x19185fd`).
        const std::uint64_t lod_tag = static_cast<std::uint64_t>(ResolveVma(0x018bfb00ULL));
        for (WcmChrNode* n = *reinterpret_cast<WcmChrNode**>(self + 0x61d0); n != nullptr;
             n = n->next) {
            std::uint8_t* chr = n->chr;
            if (!chr) continue;
            auto** vt = *reinterpret_cast<void***>(chr);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t, float)>(vt[0x100 / 8])(
                chr, 0u, n->dt);
            if (*mt_flag == 0u) {
                ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x01515630ULL)(
                    *reinterpret_cast<void**>(chr + 0x58),
                    *reinterpret_cast<const float*>(chr + 0xe0));
            } else {
                PushSingleChrTask(ez_work, chr, lod_tag);
            }
        }
        for (WcmChrNode* n = *reinterpret_cast<WcmChrNode**>(self + 0x61e0); n != nullptr;
             n = n->next) {
            std::uint8_t* chr = n->chr;
            if (!chr) continue;
            auto** vt = *reinterpret_cast<void***>(chr);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint32_t, float)>(vt[0x100 / 8])(
                chr, 0u, n->dt);
            if (*mt_flag == 0u) {
                vt = *reinterpret_cast<void***>(chr);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0x108 / 8])(chr);
            } else {
                PushSingleChrTask(ez_work, chr, 0x109ULL);
            }
        }
    }
    const std::uint64_t t_vtf8_0 = sample ? NowNs() : 0ULL;

    // Post-step 1: Active `vtbl[+0xf8]` (`ChrIns_vtf8`)
    const auto vtf8_addr = reinterpret_cast<void*>(ResolveVma(0x018bf460ULL));
    for (WcmChrNode* n = *reinterpret_cast<WcmChrNode**>(self + 0x61c0); n != nullptr; n = n->next) {
        std::uint8_t* chr = n->chr;
        if (!chr) continue;
        auto** vt = *reinterpret_cast<void***>(chr);
        void* fn = vt[0xf8 / 8];
        if (opt && fn == vtf8_addr) [[likely]] {
            GameEngine_ChrIns_vtf8(chr);
        } else {
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(fn)(chr);
        }
    }
    const std::uint64_t t_vt110_0 = sample ? NowNs() : 0ULL;

    // Post-step 2 & 3: LOD and Dormant `vtbl[+0x110]`
    for (WcmChrNode* n = *reinterpret_cast<WcmChrNode**>(self + 0x61d0); n != nullptr; n = n->next) {
        std::uint8_t* chr = n->chr;
        if (!chr) continue;
        auto** vt = *reinterpret_cast<void***>(chr);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0x110 / 8])(chr);
    }
    for (WcmChrNode* n = *reinterpret_cast<WcmChrNode**>(self + 0x61e0); n != nullptr; n = n->next) {
        std::uint8_t* chr = n->chr;
        if (!chr) continue;
        auto** vt = *reinterpret_cast<void***>(chr);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vt[0x110 / 8])(chr);
    }

    if (sample) {
        const std::uint64_t t_end = NowNs();
        g_s5_xray.wcm_sample_active = false;
        g_s5_xray.wcm_samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.wcm_n_act.fetch_add(n_act, std::memory_order_relaxed);
        g_s5_xray.wcm_n_lod.fetch_add(n_lod, std::memory_order_relaxed);
        g_s5_xray.wcm_n_dorm.fetch_add(n_dorm, std::memory_order_relaxed);
        g_s5_xray.wcm_build_ns.fetch_add(t_sort0 - t_build0, std::memory_order_relaxed);
        g_s5_xray.wcm_sort_ns.fetch_add(t_wait0 - t_sort0, std::memory_order_relaxed);
        g_s5_xray.wcm_wait0_ns.fetch_add(t_w1_pre0 - t_wait0, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_pre_ns.fetch_add(t_w1_kick0 - t_w1_pre0, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_kick_ns.fetch_add(t_w1_wait0 - t_w1_kick0, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_wake_ns.fetch_add(w1_tr.wake_ns, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_p0_ns.fetch_add(w1_tr.p0_ns, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_rest_ns.fetch_add(w1_tr.rest_ns, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_mcnt.fetch_add(w1_tr.helped, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_wait_ns.fetch_add(t_w1_post0 - t_w1_wait0, std::memory_order_relaxed);
        g_s5_xray.wcm_w1_post_ns.fetch_add(t_p2_0 - t_w1_post0, std::memory_order_relaxed);
        g_s5_xray.wcm_p2_ns.fetch_add(t_hkb0 - t_p2_0, std::memory_order_relaxed);
        g_s5_xray.wcm_hkb_ns.fetch_add(t_wait2_0 - t_hkb0, std::memory_order_relaxed);
        g_s5_xray.wcm_wait2_ns.fetch_add(t_w3_pre0 - t_wait2_0, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_pre_ns.fetch_add(t_w3_kick0 - t_w3_pre0, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_kick_ns.fetch_add(t_w3_wait0 - t_w3_kick0, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_wake_ns.fetch_add(w3_tr.wake_ns, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_p0_ns.fetch_add(w3_tr.p0_ns, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_rest_ns.fetch_add(w3_tr.rest_ns, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_mcnt.fetch_add(w3_tr.helped, std::memory_order_relaxed);
        g_s5_xray.wcm_w3_wait_ns.fetch_add(t_tail_kick0 - t_w3_wait0, std::memory_order_relaxed);
        g_s5_xray.wcm_tail_kick_ns.fetch_add(t_vtf8_0 - t_tail_kick0, std::memory_order_relaxed);
        g_s5_xray.wcm_vtf8_ns.fetch_add(t_vt110_0 - t_vtf8_0, std::memory_order_relaxed);
        g_s5_xray.wcm_vt110_ns.fetch_add(t_end - t_vt110_0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [186] 0x01e2bc10 (2,804 B) — SprjWorldNvmManager::Update
//
// Per-frame NavMesh / Havok AI update inside `FieldArea_1548740` (`0.040-0.070 ms`):
//   1. Optional block update loop (`0x1e24090`).
//   2. `SprjHkAiManager` step (`0x1dcdad0`, fixed 1/30 s step object).
//   3. Frustum planes copy (`0x1d16830`) into `SprjHkAiManager->+0x20`.
//   4. Focus-position NavMesh streaming & dynamic obstacle step (`0x12334b0` +
//      `0x1238ad0`).
//   5. Triple-nested debug-draw scan (`0x1e211b0`) across all loaded NavMesh
//      chunks + `RendMan` debug draw (`0x1dd34b0`). Mode 2 inlines the exact
//      4-instruction early-exit guard of `0x1e211b0` (`[nav+0x50] != 0 &&
//      (([nav+0x740] & 2) != 0 || [nav+0x740] >= 0x100)`) and `0x1dd34b0`'s
//      `[ai+0x100] >= 0` guard, eliminating hundreds of dead debug calls/frame
//      with 100% parity.
//   6. Final `0x123bb50` cleanup.
// ============================================================================
void PS4_SYSV_ABI GameEngine_WorldNvm_Update(void* nvm_ptr, void* cam_ptr,
                                             std::uint8_t do_blocks,
                                             std::uint8_t do_ai) noexcept {
    auto* r13 = static_cast<std::uint8_t*>(nvm_ptr);
    auto* cam = static_cast<std::uint8_t*>(cam_ptr);
    const bool opt = NativeOptActive();
    const bool sample =
        DeepXRayEnabled() &&
        ((g_s5_xray.nvm_calls.fetch_add(1ULL, std::memory_order_relaxed) & 63ULL) == 0ULL);

    *reinterpret_cast<void**>(r13 + 0x2cb0) = cam;

    const std::uint64_t t_blk0 = sample ? NowNs() : 0ULL;
    if (do_blocks != 0u) {
        const std::int32_t n_blk = *reinterpret_cast<const std::int32_t*>(r13 + 0x2bc8);
        if (n_blk > 0) {
            auto fn_blk = ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t, std::int32_t)>(
                0x01e24090ULL);
            for (std::int32_t i = 0; i < n_blk; ++i) {
                auto* base = *reinterpret_cast<std::uint8_t**>(r13 + 0x2bd0);
                fn_blk(base + static_cast<std::size_t>(i) * 0x20u, 1, 0);
            }
        }
    }
    const std::uint64_t t_ai0 = sample ? NowNs() : 0ULL;

    auto** ai_slot = GuestPtr<std::uint8_t*>(0x055401a0ULL);
    std::uint8_t* ai = *ai_slot;
    AssertNonNullWcm(ai, 0x0493ad5dULL);
    ai = *ai_slot;

    struct NvmStepObj {
        std::uintptr_t vtbl;
        std::uint32_t dt_bits;
        std::uint32_t pad;
    };
    NvmStepObj step_obj{ResolveVma(0x052efd30ULL) + 0x10u, 0x3d088889u, 0u};
    g_s5_xray.nvm_sample_active = sample;
    GameEngine_WorldNvm_UpdateAi(*reinterpret_cast<void**>(ai + 0x10), &step_obj);
    g_s5_xray.nvm_sample_active = false;

    const std::uint64_t t_fr0 = sample ? NowNs() : 0ULL;
    if (do_ai == 0u) {
        if (sample) {
            g_s5_xray.nvm_samples.fetch_add(1ULL, std::memory_order_relaxed);
            g_s5_xray.nvm_blk_ns.fetch_add(t_ai0 - t_blk0, std::memory_order_relaxed);
            g_s5_xray.nvm_ai_ns.fetch_add(t_fr0 - t_ai0, std::memory_order_relaxed);
        }
        return;
    }

    ai = *ai_slot;
    if (!opt) {
        AssertNonNullWcm(ai, 0x0493ad5dULL);
        ai = *ai_slot;
    }
    if (auto* ai20 = *reinterpret_cast<std::uint8_t**>(ai + 0x20);
        ai20 != nullptr && cam != nullptr) {
        alignas(16) float frust[24]; // 6 x vec4 (96 B)
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01d16830ULL)(frust, cam);
        std::memcpy(ai20 + 0x10, cam + 0x40, 16u);
        std::memcpy(ai20 + 0x20, frust, 96u);
    }
    const std::uint64_t t_34b0 = sample ? NowNs() : 0ULL;
    std::uint64_t t_8ad0 = t_34b0;
    std::uint64_t t_dbg0 = t_34b0;

    if (*reinterpret_cast<void**>(r13 + 0x2c18) != nullptr &&
        *reinterpret_cast<void**>(r13 + 0x2c20) != nullptr) {
        alignas(16) float focus[4];
        auto* wcm = *GuestPtr<std::uint8_t*>(0x0553e878ULL);
        if (wcm != nullptr) {
            auto** dbg_slot = GuestPtr<std::uint8_t*>(kVmaWcmDbgGlobal);
            std::uint8_t* dbg = *dbg_slot;
            if (!opt) {
                AssertNonNullWcm(dbg, 0x04935c4aULL);
                dbg = *dbg_slot;
            }
            auto* fchr = *reinterpret_cast<std::uint8_t**>(dbg + 0x108);
            if (!fchr) {
                fchr = *reinterpret_cast<std::uint8_t**>(wcm + 0x60);
            }
            if (fchr) {
                const auto* p58  = *reinterpret_cast<const std::uint8_t* const*>(fchr + 0x58);
                const auto* p08  = *reinterpret_cast<const std::uint8_t* const*>(p58 + 0x08);
                const auto* p3b0 = *reinterpret_cast<const std::uint8_t* const*>(p08 + 0x3b0);
                const auto* p68  = *reinterpret_cast<const std::uint8_t* const*>(p3b0 + 0x68);
                std::memcpy(focus, p68 + 0x1e0, 16u);
            } else {
                std::memcpy(focus, GuestPtr<void>(0x04917ba0ULL), 16u);
            }
        } else {
            auto* c = *reinterpret_cast<std::uint8_t**>(r13 + 0x2cb0);
            if (c != nullptr) {
                const auto* s30 = reinterpret_cast<const float*>(c + 0x30);
                const auto* s40 = reinterpret_cast<const float*>(c + 0x40);
                const auto* mul = GuestPtr<const float>(0x04917bb0ULL);
                for (int k = 0; k < 4; ++k) {
                    focus[k] = s30[k] * mul[k] + s40[k];
                }
            } else {
                std::memcpy(focus, GuestPtr<void>(0x04917ba0ULL), 16u);
            }
        }

        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::int32_t)>(0x012334b0ULL)(
            *reinterpret_cast<void**>(r13 + 0x2c20), focus, focus, 1);
        t_8ad0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01238ad0ULL)(
            *reinterpret_cast<void**>(r13 + 0x2c18));

        if (r13[0x2c90] == 0u) [[likely]] {
            if (r13[0x2c91] != 0u || r13[0x2c92] != 0u) [[unlikely]] {
                auto* p2c20 = *reinterpret_cast<std::uint8_t**>(r13 + 0x2c20);
                if (auto* p8 = *reinterpret_cast<std::uint8_t**>(p2c20 + 0x08); p8 != nullptr) {
                    p8[0x740] |= 2u;
                }
                if (r13[0x2c92] != 0u) {
                    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01233ac0ULL)(p2c20);
                }
            }
            if (r13[0x2c93] != 0u) [[unlikely]] {
                auto* head = *reinterpret_cast<std::uint8_t**>(r13 + 0x2c78);
                auto* cur  = *reinterpret_cast<std::uint8_t**>(head);
                while (cur != head) {
                    if (auto* rd = *reinterpret_cast<std::uint8_t**>(cur + 0x20); rd != nullptr) {
                        if (*reinterpret_cast<const float*>(r13 + 0x2c6c) >
                            *reinterpret_cast<const float*>(cur + 0x28)) {
                            rd[0x740] |= 2u;
                        }
                    }
                    if (cur[0x19] == 0u) {
                        auto* right = *reinterpret_cast<std::uint8_t**>(cur + 0x10);
                        if (right[0x19] == 0u) {
                            auto* n = right;
                            for (auto* l = *reinterpret_cast<std::uint8_t**>(n); l[0x19] == 0u;
                                 l = *reinterpret_cast<std::uint8_t**>(l)) {
                                n = l;
                            }
                            cur = n;
                        } else {
                            auto* p = *reinterpret_cast<std::uint8_t**>(cur + 0x08);
                            while (p[0x19] == 0u && cur == *reinterpret_cast<std::uint8_t**>(p + 0x10)) {
                                cur = p;
                                p = *reinterpret_cast<std::uint8_t**>(p + 0x08);
                            }
                            cur = p;
                        }
                    }
                }
            }
        }
    }
    t_dbg0 = sample ? NowNs() : 0ULL;

    struct alignas(16) NvmDbgDrawCfg {
        float c0[4];
        float c1[4];
        float c2[4];
        float c3[4];
        std::uintptr_t fn;
        std::uint32_t u48;
        std::uint8_t b4c;
        std::uint8_t b4d;
        std::uint8_t b4e;
        std::uint8_t b4f;
        std::uint8_t b50;
        std::uint8_t b51;
        std::uint8_t b52;
        std::uint8_t pad53;
    };
    static_assert(offsetof(NvmDbgDrawCfg, fn)  == 0x40u);
    static_assert(offsetof(NvmDbgDrawCfg, b4c) == 0x4cu);

    auto init_dbg_cfg = [&](NvmDbgDrawCfg& cfg) noexcept {
        std::memcpy(cfg.c0, GuestPtr<void>(0x04917be0ULL), 16u);
        std::memcpy(cfg.c1, GuestPtr<void>(0x04917ba0ULL), 16u);
        std::memcpy(cfg.c2, GuestPtr<void>(0x04917bc0ULL), 16u);
        std::memcpy(cfg.c3, GuestPtr<void>(0x04917bd0ULL), 16u);
        cfg.fn    = ResolveVma(0x01e32a60ULL);
        cfg.u48   = *reinterpret_cast<const std::uint32_t*>(r13 + 0x2c9c);
        cfg.b4c   = 1u;
        cfg.b4d   = 1u;
        cfg.b4e   = r13[0x2c94];
        cfg.b4f   = r13[0x2c95];
        cfg.b50   = r13[0x2c96];
        cfg.b51   = r13[0x2c97];
        cfg.b52   = r13[0x2c98];
        cfg.pad53 = 0u;
    };

    std::uint64_t dbg_tot = 0ULL;
    std::uint64_t dbg_called = 0ULL;

    if (r13[0x2c90] != 0u) [[unlikely]] {
        NvmDbgDrawCfg cfg{};
        init_dbg_cfg(cfg);
        ai = *ai_slot;
        AssertNonNullWcm(ai, 0x0493ad5dULL);
        ai = *ai_slot;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x01dd6ea0ULL)(
            *reinterpret_cast<void**>(ai + 0x20), *reinterpret_cast<void**>(ai + 0x10), &cfg);
    } else {
        const std::int32_t n_blk = *reinterpret_cast<const std::int32_t*>(r13 + 0x2bc8);
        if (n_blk > 0) {
            NvmDbgDrawCfg cfg{};
            bool cfg_ready = false;
            if (!opt) {
                init_dbg_cfg(cfg);
                cfg_ready = true;
            }
            auto fn_1e211b0 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01e211b0ULL);
            for (std::int32_t bi = 0; bi < n_blk; ++bi) {
                auto* blk = *reinterpret_cast<std::uint8_t**>(r13 + 0x2bd0) +
                            static_cast<std::size_t>(bi) * 0x20u;
                std::int32_t n_sub = *reinterpret_cast<const std::int32_t*>(blk + 0x08);
                if (n_sub <= 0) {
                    continue;
                }
                for (std::int32_t si = 0; si < n_sub; ++si) {
                    auto* sub = *reinterpret_cast<std::uint8_t**>(blk + 0x10) +
                                static_cast<std::size_t>(si) * 0xb0u;
                    const std::int32_t n_nav = *reinterpret_cast<const std::int32_t*>(sub + 0x58);
                    if (n_nav > 0) {
                        auto** nav_arr = *reinterpret_cast<std::uint8_t***>(sub + 0x60);
                        for (std::int32_t ni = n_nav - 1; ni >= 0; --ni) {
                            std::uint8_t* nav = nav_arr[ni];
                            if (!nav) continue;
                            ++dbg_tot;
                            if (opt) {
                                // Inline exact 4-instruction guard from `0x1e211dc..0x1e211ff`.
                                if (*reinterpret_cast<void**>(nav + 0x50) == nullptr) {
                                    continue;
                                }
                                const std::uint16_t fl =
                                    *reinterpret_cast<const std::uint16_t*>(nav + 0x740);
                                if ((fl & 2u) == 0u && fl < 0x100u) {
                                    continue;
                                }
                                if (!cfg_ready) [[unlikely]] {
                                    init_dbg_cfg(cfg);
                                    cfg_ready = true;
                                }
                            }
                            ++dbg_called;
                            fn_1e211b0(nav, &cfg);
                            nav_arr = *reinterpret_cast<std::uint8_t***>(sub + 0x60);
                        }
                        n_sub = *reinterpret_cast<const std::int32_t*>(blk + 0x08);
                    }
                }
            }
        }
    }
    const std::uint64_t t_tail0 = sample ? NowNs() : 0ULL;

    ai = *ai_slot;
    if (!opt) {
        AssertNonNullWcm(ai, 0x0493ad5dULL);
        ai = *ai_slot;
    }
    auto* ai10 = *reinterpret_cast<std::uint8_t**>(ai + 0x10);
    auto** rend_slot = GuestPtr<std::uint8_t*>(0x05540298ULL);
    if (!opt || *reinterpret_cast<const std::int32_t*>(ai10 + 0x100) >= 0) {
        std::uint8_t* rend = *rend_slot;
        AssertNonNullWcm(rend, 0x0493b1e1ULL);
        rend = *rend_slot;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01dd34b0ULL)(
            ai10, *reinterpret_cast<void**>(rend + 0x20));
    }

    // Retail `[r13+0x2ec0] == 0` and `[r13+0x2c68] == 0`; preserve debug draw paths verbatim.
    if (*reinterpret_cast<const std::uint64_t*>(r13 + 0x2ec0) != 0ULL) [[unlikely]] {
        std::uint8_t* rend = *rend_slot;
        AssertNonNullWcm(rend, 0x0493b1e1ULL);
        rend = *rend_slot;
        auto* dbg_ctx = *reinterpret_cast<std::uint8_t**>(rend + 0x20);
        const std::int32_t idx = *reinterpret_cast<const std::int32_t*>(dbg_ctx + 0x20);
        auto* st = *reinterpret_cast<std::uint8_t**>(
            (*reinterpret_cast<std::uint8_t**>(dbg_ctx + static_cast<std::size_t>(idx) * 8u + 0x10)) +
            0x40);
        if (*reinterpret_cast<std::int32_t*>(st + 0x18) != 0) {
            *reinterpret_cast<std::int32_t*>(st + 0x18) = 0;
            st[0x08] |= 4u;
        }
        if (*reinterpret_cast<std::int32_t*>(st + 0x1c) != 1) {
            *reinterpret_cast<std::int32_t*>(st + 0x1c) = 1;
            st[0x08] |= 8u;
        }
        const auto* c_bf0 = GuestPtr<const float>(0x04917bf0ULL);
        if (std::memcmp(st + 0x20, c_bf0, 16u) != 0) {
            std::memcpy(st + 0x20, c_bf0, 16u);
            st[0x08] |= 0x10u;
        }
        if (std::memcmp(st + 0x30, c_bf0, 16u) != 0) {
            std::memcpy(st + 0x30, c_bf0, 16u);
            st[0x08] |= 0x20u;
        }
        const std::uint64_t cnt = *reinterpret_cast<const std::uint64_t*>(r13 + 0x2ec0);
        const auto raw_base = reinterpret_cast<std::uintptr_t>(r13 + 0x2cb8);
        const auto aligned_base = (raw_base + 3u) & ~std::uintptr_t(3u);
        const auto* pairs = reinterpret_cast<const std::uint32_t*>(aligned_base);
        for (std::uint64_t i = 0ULL; i < cnt; ++i) {
            const std::uint32_t key = pairs[i * 2u + 0u];
            const std::int32_t tri  = static_cast<std::int32_t>(pairs[i * 2u + 1u]);
            if (key == 0xffffffffu || tri < 0) continue;
            ai = *ai_slot;
            auto* root_hdr = *reinterpret_cast<std::uint8_t**>(
                (*reinterpret_cast<std::uint8_t**>(ai + 0x10)) + 0x10);
            auto* node = *reinterpret_cast<std::uint8_t**>(root_hdr + 0x08);
            auto* best = root_hdr;
            while (node[0x19] == 0u) {
                if (*reinterpret_cast<const std::uint32_t*>(node + 0x20) < key) {
                    node = *reinterpret_cast<std::uint8_t**>(node + 0x10);
                } else {
                    best = node;
                    node = *reinterpret_cast<std::uint8_t**>(node + 0x00);
                }
            }
            if (best == root_hdr || *reinterpret_cast<const std::uint32_t*>(best + 0x20) > key) {
                continue;
            }
            auto* p28 = *reinterpret_cast<std::uint8_t**>(best + 0x28);
            if (!p28) continue;
            auto* pb8 = *reinterpret_cast<std::uint8_t**>(p28 + 0xb8);
            if (!pb8) continue;
            auto* p50 = *reinterpret_cast<std::uint8_t**>(pb8 + 0x50);
            auto* mesh = *reinterpret_cast<std::uint8_t**>(p50 + 0x28);
            alignas(16) float pt[4];
            std::memcpy(pt, GuestPtr<void>(0x04917ba0ULL), 16u);
            if (*reinterpret_cast<const std::int32_t*>(mesh + 0x118) +
                    *reinterpret_cast<const std::int32_t*>(mesh + 0x18) > tri) {
                ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t, void*)>(0x025ae440ULL)(
                    mesh, tri, pt);
                pt[3] = GuestPtr<const float>(0x04917c00ULL)[3];
            }
            alignas(16) float mat[12]{};
            mat[0] = *GuestPtr<const float>(0x04928fccULL);
            mat[3] = pt[0];
            const auto* c_c10 = GuestPtr<const float>(0x04917c10ULL);
            const auto* c_c20 = GuestPtr<const float>(0x04917c20ULL);
            mat[4] = c_c10[0]; mat[5] = c_c10[1]; mat[6] = c_c10[2]; mat[7] = pt[1] + c_c10[3];
            mat[8] = c_c20[0]; mat[9] = c_c20[1]; mat[10] = c_c20[2]; mat[11] = pt[2] + c_c20[3];
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x00f5d810ULL)(dbg_ctx, mat);
        }
    }

    const std::int32_t dbg_mode = *reinterpret_cast<const std::int32_t*>(r13 + 0x2c68);
    if (dbg_mode == 3 || dbg_mode == 2) [[unlikely]] {
        std::uint8_t* rend = *rend_slot;
        AssertNonNullWcm(rend, 0x0493b1e1ULL);
        rend = *rend_slot;
        auto* dbg_ctx = *reinterpret_cast<std::uint8_t**>(rend + 0x20);
        const std::int32_t idx = *reinterpret_cast<const std::int32_t*>(dbg_ctx + 0x20);
        auto* st = *reinterpret_cast<std::uint8_t**>(
            (*reinterpret_cast<std::uint8_t**>(dbg_ctx + static_cast<std::size_t>(idx) * 8u + 0x10)) +
            0x40);
        if (*reinterpret_cast<std::int32_t*>(st + 0x18) != 0) {
            *reinterpret_cast<std::int32_t*>(st + 0x18) = 0;
            st[0x08] |= 4u;
        }
        if (*reinterpret_cast<std::int32_t*>(st + 0x1c) != 1) {
            *reinterpret_cast<std::int32_t*>(st + 0x1c) = 1;
            st[0x08] |= 8u;
        }
        const auto* col = GuestPtr<const float>(dbg_mode == 3 ? 0x04917bf0ULL : 0x04917c40ULL);
        if (std::memcmp(st + 0x20, col, 16u) != 0) {
            std::memcpy(st + 0x20, col, 16u);
            st[0x08] |= 0x10u;
        }
        if (std::memcmp(st + 0x30, col, 16u) != 0) {
            std::memcpy(st + 0x30, col, 16u);
            st[0x08] |= 0x20u;
        }
        const auto* off_c30 = GuestPtr<const float>(0x04917c30ULL);
        alignas(16) float p0[4], p1[4];
        const auto* src0 = reinterpret_cast<const float*>(r13 + 0x2c30);
        const auto* src1 = reinterpret_cast<const float*>(r13 + (dbg_mode == 3 ? 0x2c50u : 0x2c40u));
        for (int k = 0; k < 4; ++k) {
            p0[k] = src0[k] + off_c30[k];
            p1[k] = src1[k] + off_c30[k];
        }
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, float)>(0x029adec0ULL)(
            dbg_ctx, p0, p1, *reinterpret_cast<const float*>(r13 + 0x2c60));
    }

    if (void* p2c18 = *reinterpret_cast<void**>(r13 + 0x2c18); p2c18 != nullptr) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0123bb50ULL)(p2c18);
    }

    if (sample) {
        const std::uint64_t t_end = NowNs();
        g_s5_xray.nvm_samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.nvm_blk_ns.fetch_add(t_ai0 - t_blk0, std::memory_order_relaxed);
        g_s5_xray.nvm_ai_ns.fetch_add(t_fr0 - t_ai0, std::memory_order_relaxed);
        g_s5_xray.nvm_frust_ns.fetch_add(t_34b0 - t_fr0, std::memory_order_relaxed);
        g_s5_xray.nvm_s34b0_ns.fetch_add(t_8ad0 - t_34b0, std::memory_order_relaxed);
        g_s5_xray.nvm_s8ad0_ns.fetch_add(t_dbg0 - t_8ad0, std::memory_order_relaxed);
        g_s5_xray.nvm_dbgloop_ns.fetch_add(t_tail0 - t_dbg0, std::memory_order_relaxed);
        g_s5_xray.nvm_dbg_tot.fetch_add(dbg_tot, std::memory_order_relaxed);
        g_s5_xray.nvm_dbg_called.fetch_add(dbg_called, std::memory_order_relaxed);
        g_s5_xray.nvm_tail_ns.fetch_add(t_end - t_tail0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [187] 0x01dcdad0 (1,364 B) — SprjHkAiManager::Update (WorldNvm_UpdateAi)
// Exact 1:1 port of `0x1dcdad0..0x1dce023`:
//   1. If `[self+0xf2] != 0`, walks the Dinkumware RB-tree `[self+0x10]` and
//      marks `[entry+0xc0] |= 4` for every navmesh entry whose 3D AABB
//      (`[entry+0x70..0x8c]`) overlaps `[self+0xd0..0xec]`, then clears `0xf2`.
//   2. Builds a zeroed `hkBitField` (`r14d = (r12d + 31) >> 5` words) and
//      round-robin scans `max(1, r15d / 15)` navmesh instances from
//      `[self+0xa8]`, looking up each instance's UID (`[inst+0x1d4]`) in the
//      RB-tree and transferring bit 2 (`0x04`) into `bitField`.
//   3. Walks `std::list` `[self+0x30]`, collecting dirty AI character/behavior
//      pairs (`[chr+0x28c] != 0`) into `arr1`/`arr2` and clearing `[chr+0x28c]`.
//   4. Runs Havok AI's 3-phase step (`stepSilhouettes`, `stepPathSearches`,
//      `stepCharacters`), either MT (`[self+0xf0] != 0`) or ST.
//   Mode 2 (opt): uses stack-backed `hkInplaceArray` buffers (Havok's native
//   `DONT_DEALLOCATE_FLAG = 0x80000000`) when fitting within 128 bitfield
//   words / 256 AI entries, eliminating 3 Havok heap allocs + 3 frees/frame
//   with exact heap fallback for larger counts.
// ============================================================================
void PS4_SYSV_ABI GameEngine_WorldNvm_UpdateAi(void* ai_mgr_ptr, void* step_arg_ptr) noexcept {
    auto* rbx = static_cast<std::uint8_t*>(ai_mgr_ptr);
    auto* step_arg = static_cast<const std::uint8_t*>(step_arg_ptr);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.nvm_sample_active;
    const std::uint64_t t_rr0 = sample ? NowNs() : 0ULL;

    // 1. Optional AABB dirty-flag broadcast over navmesh map [rbx+0x10].
    if (rbx[0xf2] != 0u) [[unlikely]] {
        auto* head = *reinterpret_cast<std::uint8_t**>(rbx + 0x10);
        auto* cur  = *reinterpret_cast<std::uint8_t**>(head);
        if (cur != head) {
            const auto* qmin = reinterpret_cast<const float*>(rbx + 0xd0);
            const auto* qmax = reinterpret_cast<const float*>(rbx + 0xe0);
            do {
                if (auto* entry = *reinterpret_cast<std::uint8_t**>(cur + 0x28); entry != nullptr) {
                    const auto* emin = reinterpret_cast<const float*>(entry + 0x70);
                    const auto* emax = reinterpret_cast<const float*>(entry + 0x80);
                    // Exact match to `vcmpltps` + `vorps` + `vcmpeqps` on x,y,z (NaN-preserving).
                    if (!(emax[0] < qmin[0]) && !(qmax[0] < emin[0]) &&
                        !(emax[1] < qmin[1]) && !(qmax[1] < emin[1]) &&
                        !(emax[2] < qmin[2]) && !(qmax[2] < emin[2])) {
                        entry[0xc0] |= 4u;
                    }
                }
                if (cur[0x19] == 0u) {
                    auto* right = *reinterpret_cast<std::uint8_t**>(cur + 0x10);
                    if (right[0x19] == 0u) {
                        auto* n = right;
                        for (auto* l = *reinterpret_cast<std::uint8_t**>(n); l[0x19] == 0u;
                             l = *reinterpret_cast<std::uint8_t**>(l)) {
                            n = l;
                        }
                        cur = n;
                    } else {
                        auto* p = *reinterpret_cast<std::uint8_t**>(cur + 0x08);
                        while (p[0x19] == 0u && cur == *reinterpret_cast<std::uint8_t**>(p + 0x10)) {
                            cur = p;
                            p = *reinterpret_cast<std::uint8_t**>(p + 0x08);
                        }
                        cur = p;
                    }
                }
            } while (cur != head);
        }
        rbx[0xf2] = 0u;
    }

    // 2. Build zeroed hkBitField (`bit_count = r12d`, `word_count = r14d`).
    auto* hkai_world = *reinterpret_cast<std::uint8_t**>(rbx + 0x50);
    auto* stream_col = *reinterpret_cast<std::uint8_t**>(hkai_world + 0x20);
    auto* sil_gen    = *reinterpret_cast<std::uint8_t**>(hkai_world + 0x48);
    const std::int32_t r12d  = *reinterpret_cast<const std::int32_t*>(sil_gen + 0x50);
    const std::uint32_t r15d = *reinterpret_cast<const std::uint32_t*>(stream_col + 0x20);
    const std::int32_t r14d  = (r12d + 0x1f) >> 5;

    struct HkBitField {
        std::uint32_t* data;
        std::int32_t size;
        std::int32_t cap_flags;
        std::int32_t num_bits;
    };
    struct HkPtrArray {
        void** data;
        std::int32_t size;
        std::int32_t cap_flags;
    };
    static_assert(offsetof(HkBitField, size)      == 0x08u);
    static_assert(offsetof(HkBitField, cap_flags) == 0x0cu);
    static_assert(offsetof(HkBitField, num_bits)  == 0x10u);
    static_assert(sizeof(HkPtrArray) == 16u);

    constexpr std::int32_t kBitStackWords = 128;
    constexpr std::int32_t kArrStackCap   = 256;
    std::uint32_t bit_stack[kBitStackWords];
    void* arr1_stack[kArrStackCap];
    void* arr2_stack[kArrStackCap];

    auto* alloc_b0 = GuestPtr<void*>(0x054018b0ULL);
    auto* alloc_a0 = GuestPtr<void*>(0x054018a0ULL);
    auto fn_reserve = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t, std::int32_t)>(
        0x00419040ULL);
    auto fn_grow = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(0x00419100ULL);

    HkBitField bit_field{nullptr, 0, static_cast<std::int32_t>(0x80000000u), r12d};
    if (opt && r14d > 0 && r14d <= kBitStackWords) {
        std::memset(bit_stack, 0, static_cast<std::size_t>(r14d) * sizeof(std::uint32_t));
        bit_field.data      = bit_stack;
        bit_field.size      = r14d;
        bit_field.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kBitStackWords) | 0x80000000u);
    } else {
        std::int32_t cap_words = 0;
        std::uint32_t* ptr = nullptr;
        if (r14d != 0) {
            std::int32_t req_bytes = r14d * 4;
            auto* vt = *reinterpret_cast<void***>(alloc_b0);
            auto fn_alloc = reinterpret_cast<void* (PS4_SYSV_ABI*)(void*, std::int32_t*)>(vt[4]);
            ptr = static_cast<std::uint32_t*>(fn_alloc(alloc_b0, &req_bytes));
            cap_words = req_bytes / 4;
        }
        bit_field.data      = ptr;
        bit_field.size      = r14d;
        bit_field.cap_flags = (cap_words != 0) ? cap_words : static_cast<std::int32_t>(0x80000000u);
        std::int32_t cur_cap = bit_field.cap_flags & 0x3fffffff;
        if (cur_cap < r14d) {
            std::int32_t next_cap = cur_cap * 2;
            if (next_cap < r14d) next_cap = r14d;
            fn_reserve(alloc_b0, &bit_field, next_cap, 4);
        }
        bit_field.size = r14d;
        if (r14d > 0) {
            std::memset(bit_field.data, 0, static_cast<std::size_t>(r14d) * sizeof(std::uint32_t));
        }
    }

    // 3. Round-robin scan `max(1, r15d / 15)` navmesh instances.
    if (r15d != 0u) {
        std::uint32_t step = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(r15d) * 0x88888889ULL) >> 36);
        if (step < 1u) {
            step = 1u;
        }
        std::uint32_t start = *reinterpret_cast<const std::uint32_t*>(rbx + 0xa8);
        if (start >= r15d) {
            *reinterpret_cast<std::uint32_t*>(rbx + 0xa8) = 0u;
            start = 0u;
        }
        const std::uint32_t rem = r15d - start;
        if (start + step > r15d) {
            step = rem;
        }
        const std::uint32_t end = start + step;
        if (start < end) {
            auto* inst_base = *reinterpret_cast<std::uint8_t**>(stream_col + 0x18);
            auto* map_head  = *reinterpret_cast<std::uint8_t**>(rbx + 0x10);
            for (std::uint32_t idx = start; idx < end; ++idx) {
                const std::int64_t off = static_cast<std::int64_t>(static_cast<std::int32_t>(idx)) * 48;
                auto* inst = *reinterpret_cast<std::uint8_t**>(inst_base + off);
                if (!inst) {
                    continue;
                }
                const std::uint32_t uid = *reinterpret_cast<const std::uint32_t*>(inst + 0x1d4);
                auto* lb   = map_head;
                auto* node = *reinterpret_cast<std::uint8_t**>(map_head + 0x08);
                while (node[0x19] == 0u) {
                    if (*reinterpret_cast<const std::uint32_t*>(node + 0x20) < uid) {
                        node = *reinterpret_cast<std::uint8_t**>(node + 0x10);
                    } else {
                        lb   = node;
                        node = *reinterpret_cast<std::uint8_t**>(node + 0x00);
                    }
                }
                if (lb == map_head || *reinterpret_cast<const std::uint32_t*>(lb + 0x20) > uid) {
                    continue;
                }
                auto* entry = *reinterpret_cast<std::uint8_t**>(lb + 0x28);
                if (!entry || (entry[0xc0] & 4u) == 0u) {
                    continue;
                }
                const std::int32_t word_idx = static_cast<std::int32_t>(idx) >> 5;
                bit_field.data[word_idx] |= (1u << (idx & 31u));
                entry[0xc0] &= static_cast<std::uint8_t>(~4u);
            }
        }
        *reinterpret_cast<std::uint32_t*>(rbx + 0xa8) = end;
    }

    // 4. Collect dirty AI characters from std::list [rbx+0x30] into arr1/arr2.
    HkPtrArray arr1{nullptr, 0, static_cast<std::int32_t>(0x80000000u)};
    HkPtrArray arr2{nullptr, 0, static_cast<std::int32_t>(0x80000000u)};
    const std::int32_t list_sz =
        static_cast<std::int32_t>(*reinterpret_cast<const std::uint64_t*>(rbx + 0x38));
    if (opt && list_sz <= kArrStackCap) {
        arr1.data      = arr1_stack;
        arr1.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kArrStackCap) | 0x80000000u);
        arr2.data      = arr2_stack;
        arr2.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kArrStackCap) | 0x80000000u);
    } else if (list_sz > 0) {
        fn_reserve(alloc_a0, &arr1, list_sz, 8);
        const std::int32_t list_sz2 =
            static_cast<std::int32_t>(*reinterpret_cast<const std::uint64_t*>(rbx + 0x38));
        const std::int32_t cap2 = arr2.cap_flags & 0x3fffffff;
        if (cap2 < list_sz2) {
            std::int32_t next_cap = cap2 * 2;
            if (next_cap < list_sz2) next_cap = list_sz2;
            fn_reserve(alloc_a0, &arr2, next_cap, 8);
        }
    }

    auto* lhead = *reinterpret_cast<std::uint8_t**>(rbx + 0x30);
    for (auto* lcur = *reinterpret_cast<std::uint8_t**>(lhead);
         lcur != lhead;
         lcur = *reinterpret_cast<std::uint8_t**>(lcur)) {
        auto* chr = *reinterpret_cast<std::uint8_t**>(lcur + 0x10);
        if (chr[0x28c] == 0u) {
            continue;
        }
        chr[0x28c] = 0u;
        void* p230 = *reinterpret_cast<void**>(chr + 0x230);
        if (arr1.size == (arr1.cap_flags & 0x3fffffff)) {
            fn_grow(alloc_a0, &arr1, 8);
        }
        arr1.data[arr1.size++] = p230;

        void* p238 = *reinterpret_cast<void**>(chr + 0x238);
        if (arr2.size == (arr2.cap_flags & 0x3fffffff)) {
            fn_grow(alloc_a0, &arr2, 8);
        }
        arr2.data[arr2.size++] = p238;
    }

    // 5. Execute Havok AI 3-phase step (MT or ST).
    const std::uint64_t t_sil0 = sample ? NowNs() : 0ULL;
    const bool is_mt = (rbx[0xf0] != 0u);
    const float dt = *reinterpret_cast<const float*>(step_arg + 0x08);
    void* world_cur = *reinterpret_cast<void**>(rbx + 0x50);
    std::uint64_t t_path0 = 0ULL;
    std::uint64_t t_chr0  = 0ULL;

    if (is_mt) {
        void* job_q   = *reinterpret_cast<void**>(rbx + 0x78);
        void* pool    = *reinterpret_cast<void**>(rbx + 0x80);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*)>(0x008c8360ULL)(
            world_cur, &bit_field, job_q, pool);
        t_path0 = sample ? NowNs() : 0ULL;
        world_cur = *reinterpret_cast<void**>(rbx + 0x50);
        job_q     = *reinterpret_cast<void**>(rbx + 0x78);
        pool      = *reinterpret_cast<void**>(rbx + 0x80);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x00895bd0ULL)(
            world_cur, job_q, pool);
        t_chr0 = sample ? NowNs() : 0ULL;
        world_cur = *reinterpret_cast<void**>(rbx + 0x50);
        job_q     = *reinterpret_cast<void**>(rbx + 0x78);
        pool      = *reinterpret_cast<void**>(rbx + 0x80);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, float)>(0x008a07a0ULL)(
            world_cur, &arr1, &arr2, job_q, pool, dt);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x008c8350ULL)(world_cur, &bit_field);
        t_path0 = sample ? NowNs() : 0ULL;
        world_cur = *reinterpret_cast<void**>(rbx + 0x50);
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x00897390ULL)(world_cur);
        t_chr0 = sample ? NowNs() : 0ULL;
        world_cur = *reinterpret_cast<void**>(rbx + 0x50);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, float)>(0x008a0790ULL)(
            world_cur, &arr1, &arr2, dt);
    }

    const std::uint64_t t_end = sample ? NowNs() : 0ULL;

    // 6. Release any heap-backed Havok arrays (`cap_flags >= 0`, i.e., bit 31 clear).
    if (arr2.cap_flags >= 0) {
        auto* vt = *reinterpret_cast<void***>(alloc_a0);
        auto fn_free = reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(vt[5]);
        fn_free(alloc_a0, arr2.data, arr2.cap_flags * 8);
    }
    if (arr1.cap_flags >= 0) {
        auto* vt = *reinterpret_cast<void***>(alloc_a0);
        auto fn_free = reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(vt[5]);
        fn_free(alloc_a0, arr1.data, arr1.cap_flags * 8);
    }
    if (bit_field.cap_flags >= 0) {
        auto* vt = *reinterpret_cast<void***>(alloc_b0);
        auto fn_free = reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(vt[5]);
        fn_free(alloc_b0, bit_field.data, bit_field.cap_flags * 4);
    }

    if (sample) {
        g_s5_xray.nvm_ai_mt.fetch_add(is_mt ? 1ULL : 0ULL, std::memory_order_relaxed);
        g_s5_xray.nvm_ai_sec.fetch_add(static_cast<std::uint64_t>(r15d), std::memory_order_relaxed);
        g_s5_xray.nvm_ai_dirty.fetch_add(static_cast<std::uint64_t>(arr1.size),
                                         std::memory_order_relaxed);
        g_s5_xray.nvm_ai_rr_ns.fetch_add(t_sil0 - t_rr0, std::memory_order_relaxed);
        g_s5_xray.nvm_ai_sil_ns.fetch_add(t_path0 - t_sil0, std::memory_order_relaxed);
        g_s5_xray.nvm_ai_path_ns.fetch_add(t_chr0 - t_path0, std::memory_order_relaxed);
        g_s5_xray.nvm_ai_chr_ns.fetch_add(t_end - t_chr0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [189] 0x012e4120 (772 B) — SprjWorldBlockAi::Update (WorldBlockAi_Update)
// Exact 1:1 port of `0x12e4120..0x12e440a`:
//   1. Runs the 6-state lifecycle switch at `[self+0x18]`.
//   2. Early-returns if `[[self+0x8] + 0x90] == 0`.
//   3. Updates up to 4 perception/threat lists via `0x12d41d0` (`+0x70..+0x88`,
//      note `+0x78/+0x80/+0x88` are gated by `+0x70 != nullptr` in PS4).
//   4. Updates AI group entries in `[self+0xb8]` via `0x12b9230`.
//   5. Decrements timers `[entry+0x2c] -= dt` in `[self+0xc0]` (`stride 0x60`)
//      and erases entries where `!(0.0f < timer)` (O(N) in-place compaction
//      preserving exact element order and NaN behavior).
//   6. Calls `[self+0xc8]->vt[2](self_c8, &arg, [[self+0x8]+0x30])` if non-null.
// ============================================================================
void PS4_SYSV_ABI GameEngine_WorldBlockAi_Update(void* block_ai_ptr, float dt) noexcept {
    auto* r14 = static_cast<std::uint8_t*>(block_ai_ptr);
    const bool sample = g_s5_xray.wai_sample_active;
    if (sample) {
        g_s5_xray.wai_sub_cnt.fetch_add(1ULL, std::memory_order_relaxed);
    }

    auto* state_ptr = reinterpret_cast<std::uint32_t*>(r14 + 0x18);
    switch (*state_ptr) {
        case 0u:
            *state_ptr = 1u;
            break;
        case 1u:
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x012e3a40ULL)(r14);
            break;
        case 2u:
            if (r14[0x1d] != 0u) {
                r14[0x1d] = 0u;
                *state_ptr = 3u;
            }
            break;
        case 3u:
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x012e25a0ULL)(r14);
            *state_ptr = 4u;
            break;
        case 4u:
            *state_ptr = 5u;
            break;
        case 5u:
            if (r14[0x1c] != 0u) {
                *state_ptr = 0u;
                r14[0x1c] = 0u;
                ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t)>(0x012e3080ULL)(r14, 0);
            }
            break;
        default:
            break;
    }

    auto* owner = *reinterpret_cast<std::uint8_t**>(r14 + 0x08);
    if (owner[0x90] == 0u) {
        return;
    }
    if (sample) {
        g_s5_xray.wai_act_cnt.fetch_add(1ULL, std::memory_order_relaxed);
    }

    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    if (void* p70 = *reinterpret_cast<void**>(r14 + 0x70); p70 != nullptr) {
        auto fn_12d41d0 = ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x012d41d0ULL);
        fn_12d41d0(p70, dt);
        if (void* p78 = *reinterpret_cast<void**>(r14 + 0x78); p78 != nullptr) {
            fn_12d41d0(p78, dt);
        }
        if (void* p80 = *reinterpret_cast<void**>(r14 + 0x80); p80 != nullptr) {
            fn_12d41d0(p80, dt);
        }
        if (void* p88 = *reinterpret_cast<void**>(r14 + 0x88); p88 != nullptr) {
            fn_12d41d0(p88, dt);
        }
    }
    const std::uint64_t t1 = sample ? NowNs() : 0ULL;

    struct BlockAiStepArg {
        std::uintptr_t vtbl;
        float dt;
        std::uint32_t pad;
    };
    const std::uintptr_t arg_vtbl = ResolveVma(0x052efd30ULL) + 0x10u;

    std::uint64_t b9230_cnt = 0ULL;
    if (auto* pb8 = *reinterpret_cast<std::uint8_t**>(r14 + 0xb8); pb8 != nullptr) {
        auto** cur = *reinterpret_cast<void***>(pb8 + 0x08);
        auto** end = *reinterpret_cast<void***>(pb8 + 0x10);
        if (cur != end) {
            BlockAiStepArg arg{arg_vtbl, dt, 0u};
            auto fn_12b9230 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x012b9230ULL);
            for (; cur != end; ++cur) {
                fn_12b9230(*cur, &arg);
                ++b9230_cnt;
            }
        }
    }
    const std::uint64_t t2 = sample ? NowNs() : 0ULL;

    if (auto* pc0 = *reinterpret_cast<std::uint8_t**>(r14 + 0xc0); pc0 != nullptr) {
        auto* beg = *reinterpret_cast<std::uint8_t**>(pc0 + 0x08);
        auto* end = *reinterpret_cast<std::uint8_t**>(pc0 + 0x10);
        if (beg != end) {
            auto* dst = beg;
            for (auto* src = beg; src != end; src += 0x60u) {
                const float next_t = *reinterpret_cast<const float*>(src + 0x2c) - dt;
                *reinterpret_cast<float*>(src + 0x2c) = next_t;
                // Exact match to `vucomiss 0.0f, [rsi+0x2c]; jb keep` (keeps iff 0.0f < next_t).
                if (0.0f < next_t) {
                    if (dst != src) {
                        std::memcpy(dst, src, 0x60u);
                    }
                    dst += 0x60u;
                }
            }
            if (dst != end) {
                *reinterpret_cast<std::uint8_t**>(pc0 + 0x10) = dst;
            }
        }
    }
    const std::uint64_t t3 = sample ? NowNs() : 0ULL;

    if (auto* pc8 = *reinterpret_cast<std::uint8_t**>(r14 + 0xc8); pc8 != nullptr) {
        owner = *reinterpret_cast<std::uint8_t**>(r14 + 0x08);
        const std::uint32_t owner_id = *reinterpret_cast<const std::uint32_t*>(owner + 0x30);
        auto* vt = *reinterpret_cast<void***>(pc8);
        auto fn_vt10 =
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::uint32_t)>(vt[2]);
        BlockAiStepArg arg{arg_vtbl, dt, 0u};
        fn_vt10(pc8, &arg, owner_id);
    }

    if (sample) {
        const std::uint64_t t4 = NowNs();
        g_s5_xray.wai_d41d0_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        g_s5_xray.wai_b9230_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
        g_s5_xray.wai_b9230_cnt.fetch_add(b9230_cnt, std::memory_order_relaxed);
        g_s5_xray.wai_tmr_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
        g_s5_xray.wai_vt10_ns.fetch_add(t4 - t3, std::memory_order_relaxed);
    }
}

// ============================================================================
// [188] 0x012e1e10 (388 B) — SprjWorldAreaAi::Update (WorldAreaAi_Update)
// Exact 1:1 port of `0x12e1e10..0x12e1f7b`.
// ============================================================================
void PS4_SYSV_ABI GameEngine_WorldAreaAi_Update(void* area_ai_ptr, float dt) noexcept {
    auto* r13 = static_cast<std::uint8_t*>(area_ai_ptr);
    // Prime stride 61 (`gcd(14, 61) == 1`) ensures all 14 area blocks (even & odd) are sampled.
    const bool sample =
        DeepXRayEnabled() &&
        ((g_s5_xray.wai_calls.fetch_add(1ULL, std::memory_order_relaxed) % 61ULL) == 0ULL);

    auto* state_ptr = reinterpret_cast<std::uint32_t*>(r13 + 0x20);
    const std::uint32_t state = *state_ptr;
    switch (state) {
        case 0u:
            *state_ptr = 1u;
            [[fallthrough]];
        case 1u:
            *state_ptr = 2u;
            break;
        case 2u:
            if (r13[0x25] != 0u) {
                r13[0x25] = 0u;
                *state_ptr = 3u;
            }
            break;
        case 3u: {
            auto** dbg_slot = GuestPtr<void*>(0x054b3570ULL);
            void* dbg_mgr = *dbg_slot;
            if (!dbg_mgr) {
                AssertNonNullWcm(dbg_mgr, 0x0493b41eULL);
                dbg_mgr = *dbg_slot;
            }
            void* self_arg = r13;
            std::uint64_t scope_guard = 0ULL;
            ResolveFn<void (PS4_SYSV_ABI*)(void*, const void*)>(0x00faeaf0ULL)(
                &scope_guard, GuestPtr<const void>(0x04946ab0ULL));
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t, std::int32_t)>(
                0x00fa33a0ULL)(dbg_mgr, &self_arg, 1, 1);
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x00faebc0ULL)(&scope_guard);
            *state_ptr = 4u;
            break;
        }
        case 4u:
            *state_ptr = 5u;
            break;
        case 5u:
            if (r13[0x24] != 0u) {
                *state_ptr = 0u;
                r13[0x24] = 0u;
                ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x012e1cd0ULL)(r13);
                if (*state_ptr == 1u) {
                    *state_ptr = 2u;
                }
            }
            break;
        default:
            if (state == 1u) {
                *state_ptr = 2u;
            }
            break;
    }

    const std::int32_t n_sub = *reinterpret_cast<const std::int32_t*>(r13 + 0x10);
    if (n_sub > 0) {
        g_s5_xray.wai_sample_active = sample;
        for (std::int32_t i = 0; i < n_sub; ++i) {
            auto* base = *reinterpret_cast<std::uint8_t**>(r13 + 0x18);
            GameEngine_WorldBlockAi_Update(base + static_cast<std::size_t>(i) * 0xd8u, dt);
        }
        g_s5_xray.wai_sample_active = false;
    }
    if (sample) {
        g_s5_xray.wai_samples.fetch_add(1ULL, std::memory_order_relaxed);
    }
}

// ============================================================================
// [190] 0x01515cc0 (384 B) — ChrRagdollCtrl::Update (ChrRagdollCtrl_Update)
// Exact 1:1 port of `0x1515cc0..0x1515e40`.
// Syncs requested ragdoll state `[self+0x144]` against current `[self+0x148]`
// and tail-calls `GameEngine_ChrRagdollCtrl_StepPose(self, self + 0x90, dt)`.
// ============================================================================
void PS4_SYSV_ABI GameEngine_ChrRagdollCtrl_Update(void* rag_ctrl_ptr, float dt) noexcept {
    auto* rbx = static_cast<std::uint8_t*>(rag_ctrl_ptr);
    auto* rag = *reinterpret_cast<std::uint8_t**>(rbx + 0x20);
    if (!rag) {
        return;
    }

    const std::int32_t req = *reinterpret_cast<const std::int32_t*>(rbx + 0x144);
    const std::int32_t cur = *reinterpret_cast<const std::int32_t*>(rbx + 0x148);
    auto fn_1516520 = ResolveFn<void (PS4_SYSV_ABI*)(void*, std::uint16_t)>(0x01516520ULL);

    if (req != cur) {
        if (req >= 0) {
            if (req == 2) {
                *reinterpret_cast<std::int32_t*>(rag + 0xd4) = 4;
                *reinterpret_cast<std::int32_t*>(rag + 0xc4) = 4;
                fn_1516520(rbx, *reinterpret_cast<const std::uint16_t*>(rbx + 0x114));
            } else if (req == 1) {
                *reinterpret_cast<std::int32_t*>(rag + 0xd4) = 2;
                *reinterpret_cast<std::int32_t*>(rag + 0xc4) = 2;
                *reinterpret_cast<std::uint32_t*>(rbx + 0x14c) = 0x3f800000u; // 1.0f
                fn_1516520(rbx, *reinterpret_cast<const std::uint16_t*>(rbx + 0x114));
            } else if (req == 0) {
                auto* c08  = *reinterpret_cast<std::uint8_t**>(rbx + 0x08);
                auto* c3b0 = *reinterpret_cast<std::uint8_t**>(c08 + 0x3b0);
                auto* c98  = *reinterpret_cast<std::uint8_t**>(c3b0 + 0x98);
                auto* c8   = *reinterpret_cast<std::uint8_t**>(c98 + 0x08);
                auto* ctrl = *reinterpret_cast<std::uint8_t**>(c8 + 0x58);
                if (auto* crag = *reinterpret_cast<std::uint8_t**>(ctrl + 0x20); crag != nullptr) {
                    *reinterpret_cast<std::int32_t*>(crag + 0xd4) = 1;
                    *reinterpret_cast<std::int32_t*>(crag + 0xc4) = 1;
                    fn_1516520(ctrl, *reinterpret_cast<const std::uint16_t*>(ctrl + 0x114));
                }
            }
        } else {
            if (cur == 2 || cur == 1) {
                *reinterpret_cast<std::int32_t*>(rag + 0xd4) = 0;
                *reinterpret_cast<std::int32_t*>(rag + 0xc4) = 0;
                *reinterpret_cast<std::int32_t*>(rbx + 0x144) = -1;
                *reinterpret_cast<std::uint32_t*>(rbx + 0x14c) = 0u;
                fn_1516520(rbx, *reinterpret_cast<const std::uint16_t*>(rbx + 0x114));
            } else if (cur == 0) {
                auto* c08  = *reinterpret_cast<std::uint8_t**>(rbx + 0x08);
                auto* c3b0 = *reinterpret_cast<std::uint8_t**>(c08 + 0x3b0);
                auto* c98  = *reinterpret_cast<std::uint8_t**>(c3b0 + 0x98);
                auto* c8   = *reinterpret_cast<std::uint8_t**>(c98 + 0x08);
                auto* ctrl = *reinterpret_cast<std::uint8_t**>(c8 + 0x58);
                if (auto* crag = *reinterpret_cast<std::uint8_t**>(ctrl + 0x20); crag != nullptr) {
                    *reinterpret_cast<std::int32_t*>(crag + 0xd4) = 0;
                    *reinterpret_cast<std::int32_t*>(crag + 0xc4) = 0;
                    *reinterpret_cast<std::uint32_t*>(ctrl + 0x14c) = 0u;
                    fn_1516520(ctrl, *reinterpret_cast<const std::uint16_t*>(ctrl + 0x114));
                }
            }
        }
    }

    rag = *reinterpret_cast<std::uint8_t**>(rbx + 0x20);
    *reinterpret_cast<float*>(rag + 0xc8) = *reinterpret_cast<const float*>(rbx + 0x14c);
    GameEngine_ChrRagdollCtrl_StepPose(rbx, rbx + 0x90, dt);
}

// ============================================================================
// [191] 0x01515ec0 (405 B) — ChrRagdollCtrl::StepPose (ChrRagdollCtrl_StepPose)
// Exact 1:1 port of `0x1515ec0..0x1516055`.
// Lazily finalizes the character's bone pose (`0x1d3c500` via atomic CAS) and
// dispatches to `0x180df90` (active), `0x1811040` (LOD), or `0x1811650` (idle).
// ============================================================================
void PS4_SYSV_ABI GameEngine_ChrRagdollCtrl_StepPose(void* rag_ctrl_ptr, void* mat3x4_ptr,
                                                     float /*dt*/) noexcept {
    auto* rbx = static_cast<std::uint8_t*>(rag_ctrl_ptr);
    if (*reinterpret_cast<void**>(rbx + 0x20) == nullptr) {
        return;
    }
    const bool sample = g_s5_xray.wcm_sample_active;

    auto* chr  = *reinterpret_cast<std::uint8_t**>(rbx + 0x08);
    auto* m3b0 = *reinterpret_cast<std::uint8_t**>(chr + 0x3b0);
    auto* m30  = *reinterpret_cast<std::uint8_t**>(m3b0 + 0x30);
    std::uint8_t* pose_holder = nullptr;
    if (m30 != nullptr && m30[0x384] != 0u) {
        pose_holder = *reinterpret_cast<std::uint8_t**>(m30 + 0x28);
    } else {
        auto* p10 = *reinterpret_cast<std::uint8_t**>(rbx + 0x10);
        pose_holder = *reinterpret_cast<std::uint8_t**>(p10 + 0x20);
    }

    if ((pose_holder[0x0c] & 1u) != 0u) {
        std::uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(
                reinterpret_cast<std::uint32_t*>(pose_holder + 0x10),
                &expected, 1u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            const std::uint64_t t0 = sample ? NowNs() : 0ULL;
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01d3c500ULL)(pose_holder);
            if (sample) {
                g_s5_xray.rag_d3c5_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
                g_s5_xray.rag_d3c5_cnt.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }
    }
    void* bone_pose = pose_holder + 0x38;

    chr = *reinterpret_cast<std::uint8_t**>(rbx + 0x08);
    if (!chr) {
        return;
    }

    auto call_1811650 = [&]() noexcept {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        const float c_dt  = BbFrameRate::LiveDt();                 // mirrors 0x1515fab LIVE(dt)
        const float c_900 = *GuestPtr<const float>(0x04926370ULL); // 900.0f
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, float, float)>(0x01811650ULL)(
            *reinterpret_cast<void**>(rbx + 0x20), mat3x4_ptr, bone_pose, c_dt, c_900);
        if (sample) {
            g_s5_xray.rag_11650_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s5_xray.rag_11650_cnt.fetch_add(1ULL, std::memory_order_relaxed);
        }
    };

    auto* c18 = *reinterpret_cast<std::uint8_t**>(chr + 0x18);
    const std::uint8_t fl20 = c18[0x20];
    if ((fl20 & 1u) != 0u) {
        call_1811650();
        return;
    }
    if ((fl20 & 2u) != 0u) {
        auto* p30 = *reinterpret_cast<std::uint8_t**>(c18 + 0x30);
        if (!p30 || (p30[0x18] & 1u) == 0u) {
            call_1811650();
            return;
        }
    }
    if (*reinterpret_cast<const std::int32_t*>(c18 + 0x10) != 4) {
        call_1811650();
        return;
    }

    const std::int32_t lod = *reinterpret_cast<const std::int32_t*>(chr + 0xe4);
    if (lod < 0) {
        call_1811650();
        return;
    }
    if (lod == 0) {
        auto* rag  = *reinterpret_cast<std::uint8_t**>(rbx + 0x20);
        auto* c3b0 = *reinterpret_cast<std::uint8_t**>(chr + 0x3b0);
        auto* c68  = *reinterpret_cast<std::uint8_t**>(c3b0 + 0x68);
        const float y_off = *reinterpret_cast<const float*>(c68 + 0x354);
        const auto* base_pos = reinterpret_cast<const float*>(c68 + 0x1e0);
        const auto* up_vec   = GuestPtr<const float>(0x048f5660ULL); // (0, 1, 0, 0)
        alignas(16) float p150[4];
        for (int k = 0; k < 4; ++k) {
            p150[k] = y_off * up_vec[k] + base_pos[k];
        }
        std::memcpy(rag + 0x150, p150, 16u);
        rag[0x160] = 1u;

        chr  = *reinterpret_cast<std::uint8_t**>(rbx + 0x08);
        rag  = *reinterpret_cast<std::uint8_t**>(rbx + 0x20);
        c3b0 = *reinterpret_cast<std::uint8_t**>(chr + 0x3b0);
        c68  = *reinterpret_cast<std::uint8_t**>(c3b0 + 0x68);
        const float c_one = *GuestPtr<const float>(0x04926368ULL); // 1.0f
        const std::uint32_t flag =
            (c_one > *reinterpret_cast<const float*>(c68 + 0x2f4)) ? 1u : 0u;
        const float c_dt = BbFrameRate::LiveDt();                 // mirrors 0x1516030 LIVE(dt)
        const float c_30 = *GuestPtr<const float>(0x0492636cULL); // 30.0f
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, float, float)>(
            0x0180df90ULL)(rag, mat3x4_ptr, bone_pose, flag, c_dt, c_30);
        if (sample) {
            g_s5_xray.rag_df90_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s5_xray.rag_df90_cnt.fetch_add(1ULL, std::memory_order_relaxed);
        }
        return;
    }

    // lod > 0: throttled LOD ragdoll update `0x1811040`.
    const float c_dt  = *GuestPtr<const float>(0x04926364ULL); // 1/30f
    const float c_dur = static_cast<float>(lod) * c_dt;
    const std::uint32_t flag = ((chr[0x1e1] & 4u) == 0u) ? 1u : 0u;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, float, float)>(
        0x01811040ULL)(*reinterpret_cast<void**>(rbx + 0x20), mat3x4_ptr, bone_pose, flag, c_dt,
                       c_dur);
    if (sample) {
        g_s5_xray.rag_11040_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        g_s5_xray.rag_11040_cnt.fetch_add(1ULL, std::memory_order_relaxed);
    }
}

// ============================================================================
// [192] 0x0180f5e0 (1,477 B) — SprjRagdoll::BlendPose (SprjRagdoll_BlendPose)
// Exact 1:1 port of `0x180f5e0..0x180fba4`.
// Mode 2 (opt): replaces the 4 temporary `hkaPose` heap arrays (up to 8 calls
// to `0x419040` + 4 frees/char) with stack-backed `hkInplaceArray` buffers
// (`DONT_DEALLOCATE_FLAG = 0x80000000`) when `aligned_bones <= 128 &&
// aligned_floats <= 64`, with exact heap fallback for larger skeletons.
// ============================================================================
void PS4_SYSV_ABI GameEngine_SprjRagdoll_BlendPose(void* ragdoll_ptr, void* world_from_model,
                                                   void* bone_pose, float weight) noexcept {
    auto* self = static_cast<std::uint8_t*>(ragdoll_ptr);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.wcm_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    const float c_one  = *GuestPtr<const float>(0x049275f0ULL); // 1.0f
    const float c_step = BbFrameRate::LiveDt();                 // mirrors 0x180f647 LIVE(dt)

    float cur_w = *reinterpret_cast<const float*>(self + 0x1c0);
    if (c_one > cur_w) {
        auto* hk_mgr = *GuestPtr<std::uint8_t*>(0x0553d700ULL);
        auto* r14    = *reinterpret_cast<std::uint8_t**>(hk_mgr + 0x28);
        cur_w = cur_w + c_step;
        if (cur_w > c_one) {
            cur_w = c_one;
        }
        *reinterpret_cast<float*>(self + 0x1c0) = cur_w;

        auto* rag_inst = *reinterpret_cast<std::uint8_t**>(self + 0x38);
        const std::int32_t n_con = *reinterpret_cast<const std::int32_t*>(rag_inst + 0x38);
        if (n_con > 0) {
            for (std::int32_t i = 0; i < n_con; ++i) {
                auto* world  = *reinterpret_cast<std::uint8_t**>(r14 + 0x08);
                auto* c_ids  = *reinterpret_cast<const std::uint32_t**>(rag_inst + 0x30);
                const std::uint64_t cid = c_ids[i];
                auto* c_arr  = *reinterpret_cast<std::uint8_t**>(world + 0x128);
                auto* con    = *reinterpret_cast<std::uint8_t**>(c_arr + cid * 0x38u + 0x08u);
                auto** vt    = *reinterpret_cast<void***>(con);
                const std::int32_t ctype =
                    reinterpret_cast<std::int32_t (PS4_SYSV_ABI*)(void*)>(vt[5])(con);
                if (ctype == 7) {
                    const float w1c0 = *reinterpret_cast<const float*>(self + 0x1c0);
                    *reinterpret_cast<float*>(con + 0x140) = w1c0;
                    *reinterpret_cast<float*>(con + 0x160) = w1c0;
                    *reinterpret_cast<float*>(con + 0x180) = w1c0;
                }
            }
        }
    }

    auto fn_6c59f0 = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x006c59f0ULL);
    auto fn_6e8d40 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x006e8d40ULL);
    auto fn_6b3e40 =
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t)>(0x006b3e40ULL);

    // Exact IEEE-754 match to `vucomiss weight, 1.0f; jae full_copy; vucomiss weight, 0.0f; jbe ret`.
    if (weight >= c_one) {
        auto* rag_inst = *reinterpret_cast<void**>(self + 0x38);
        void* p88 = *reinterpret_cast<void**>(self + 0x88);
        void* arr = fn_6c59f0(p88);
        fn_6e8d40(rag_inst, *reinterpret_cast<void**>(arr), world_from_model);
        const std::uint32_t fl = (static_cast<std::int8_t>(self[0xdc]) <= 0) ? 1u : 0u;
        fn_6b3e40(*reinterpret_cast<void**>(self + 0x28), *reinterpret_cast<void**>(self + 0x88),
                  bone_pose, fl);
        self[0x163] = 1u;
        if (sample) {
            g_s5_xray.rag_f5e0_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s5_xray.rag_f5e0_cnt.fetch_add(1ULL, std::memory_order_relaxed);
        }
        return;
    }
    if (!(weight > 0.0f)) {
        if (sample) {
            g_s5_xray.rag_f5e0_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s5_xray.rag_f5e0_cnt.fetch_add(1ULL, std::memory_order_relaxed);
        }
        return;
    }

    // 0.0f < weight < 1.0f: construct temporary hkaPose, fetch ragdoll pose, blend into [self+0x88].
    struct HkArrayRaw {
        void* data;
        std::int32_t size;
        std::int32_t cap_flags;
    };
    struct HkaPoseRaw {
        void* skeleton;        // +0x00
        HkArrayRaw local_pose; // +0x08 (elem 0x30)
        HkArrayRaw model_pose; // +0x18 (elem 0x30)
        HkArrayRaw bone_flags; // +0x28 (elem 0x04)
        std::uint8_t model_in_sync;  // +0x38
        std::uint8_t local_in_sync;  // +0x39
        std::uint8_t pad[6];
        HkArrayRaw float_slots; // +0x40 (elem 0x04)
    };
    static_assert(offsetof(HkaPoseRaw, local_pose)  == 0x08u);
    static_assert(offsetof(HkaPoseRaw, model_pose)  == 0x18u);
    static_assert(offsetof(HkaPoseRaw, bone_flags)  == 0x28u);
    static_assert(offsetof(HkaPoseRaw, float_slots) == 0x40u);

    auto* rag_inst = *reinterpret_cast<std::uint8_t**>(self + 0x38);
    auto* skel     = *reinterpret_cast<std::uint8_t**>(rag_inst + 0x40);
    const std::int32_t n_bones  = *reinterpret_cast<const std::int32_t*>(skel + 0x30);
    const std::int32_t a_bones  = (n_bones + 3) & ~3;
    const std::int32_t n_floats = *reinterpret_cast<const std::int32_t*>(skel + 0x60);
    const std::int32_t a_floats = (n_floats + 3) & ~3;

    constexpr std::int32_t kMaxStackBones  = 128;
    constexpr std::int32_t kMaxStackFloats = 64;
    alignas(16) std::uint8_t local_buf[kMaxStackBones * 0x30];
    alignas(16) std::uint8_t model_buf[kMaxStackBones * 0x30];
    std::uint32_t flags_buf[kMaxStackBones];
    float floats_buf[kMaxStackFloats];

    HkaPoseRaw tmp_pose{};
    tmp_pose.skeleton             = skel;
    tmp_pose.local_pose.cap_flags = static_cast<std::int32_t>(0x80000000u);
    tmp_pose.model_pose.cap_flags = static_cast<std::int32_t>(0x80000000u);
    tmp_pose.bone_flags.cap_flags = static_cast<std::int32_t>(0x80000000u);
    tmp_pose.float_slots.cap_flags = static_cast<std::int32_t>(0x80000000u);

    auto* alloc_b0 = GuestPtr<void*>(0x054018b0ULL);
    if (opt && a_bones <= kMaxStackBones && a_floats <= kMaxStackFloats) {
        tmp_pose.local_pose.data      = local_buf;
        tmp_pose.local_pose.size      = n_bones;
        tmp_pose.local_pose.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kMaxStackBones) | 0x80000000u);
        tmp_pose.model_pose.data      = model_buf;
        tmp_pose.model_pose.size      = n_bones;
        tmp_pose.model_pose.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kMaxStackBones) | 0x80000000u);
        tmp_pose.bone_flags.data      = flags_buf;
        tmp_pose.bone_flags.size      = n_bones;
        tmp_pose.bone_flags.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kMaxStackBones) | 0x80000000u);
        tmp_pose.float_slots.data      = floats_buf;
        tmp_pose.float_slots.size      = n_floats;
        tmp_pose.float_slots.cap_flags = static_cast<std::int32_t>(
            static_cast<std::uint32_t>(kMaxStackFloats) | 0x80000000u);
        if (n_floats > 0) {
            std::memset(floats_buf, 0, static_cast<std::size_t>(n_floats) * sizeof(float));
        }
    } else {
        auto fn_reserve =
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t, std::int32_t)>(
                0x00419040ULL);
        auto reserve_to = [&](HkArrayRaw& a, std::int32_t cap_req, std::int32_t elem_sz) noexcept {
            if ((a.cap_flags & 0x3fffffff) < cap_req) {
                fn_reserve(alloc_b0, &a, cap_req, elem_sz);
            }
        };
        if (a_bones > 0) {
            reserve_to(tmp_pose.model_pose, a_bones, 0x30);
            reserve_to(tmp_pose.local_pose, a_bones, 0x30);
            reserve_to(tmp_pose.bone_flags, a_bones, 0x04);
        }
        tmp_pose.model_pose.size = n_bones;
        tmp_pose.local_pose.size = n_bones;
        tmp_pose.bone_flags.size = n_bones;
        if (a_floats > 0) {
            reserve_to(tmp_pose.float_slots, a_floats, 0x04);
        }
        if (n_floats > 0) {
            std::memset(tmp_pose.float_slots.data, 0,
                        static_cast<std::size_t>(n_floats) * sizeof(float));
        }
        tmp_pose.float_slots.size = n_floats;
    }

    void* tmp_model_arr = fn_6c59f0(&tmp_pose);
    fn_6e8d40(rag_inst, *reinterpret_cast<void**>(tmp_model_arr), world_from_model);

    void* src_local_arr = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x006c4c90ULL)(&tmp_pose);
    void* dst_local_arr = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x006c5920ULL)(
        *reinterpret_cast<void**>(self + 0x88));

    auto* skel2 = *reinterpret_cast<std::uint8_t**>(
        (*reinterpret_cast<std::uint8_t**>(self + 0x38)) + 0x40);
    const std::int32_t n_blend = *reinterpret_cast<const std::int32_t*>(skel2 + 0x30);
    if (n_blend > 0) {
        const float inv_w = 1.0f - weight;
        auto* src = *reinterpret_cast<const float**>(src_local_arr);
        auto* dst = *reinterpret_cast<float**>(dst_local_arr);
        for (std::int32_t i = 0; i < n_blend; ++i) {
            // Translation (+0x00) and Scale (+0x20): linear lerp.
            for (int k = 0; k < 4; ++k) {
                dst[k]     = dst[k] + weight * (src[k] - dst[k]);
                dst[8 + k] = dst[8 + k] + weight * (src[8 + k] - dst[8 + k]);
            }
            // Rotation quaternion (+0x10): shortest-arc NLerp.
            const float dot = dst[4] * src[4] + dst[5] * src[5] + dst[6] * src[6] + dst[7] * src[7];
            const float sw  = (dot < 0.0f) ? -weight : weight;
            float q0 = inv_w * dst[4] + sw * src[4];
            float q1 = inv_w * dst[5] + sw * src[5];
            float q2 = inv_w * dst[6] + sw * src[6];
            float q3 = inv_w * dst[7] + sw * src[7];
            const float len2 = q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3;
            const float inv_len = 1.0f / std::sqrt(len2);
            dst[4] = q0 * inv_len;
            dst[5] = q1 * inv_len;
            dst[6] = q2 * inv_len;
            dst[7] = q3 * inv_len;
            src += 12;
            dst += 12;
        }
    }

    const std::uint32_t fl = (static_cast<std::int8_t>(self[0xdc]) <= 0) ? 1u : 0u;
    fn_6b3e40(*reinterpret_cast<void**>(self + 0x28), *reinterpret_cast<void**>(self + 0x88),
              bone_pose, fl);
    self[0x163] = 1u;

    auto free_if_heap = [&](HkArrayRaw& a, std::int32_t elem_sz) noexcept {
        if (a.cap_flags >= 0) {
            auto* vt = *reinterpret_cast<void***>(alloc_b0);
            auto fn_free =
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::int32_t)>(vt[5]);
            fn_free(alloc_b0, a.data, (a.cap_flags & 0x3fffffff) * elem_sz);
        }
    };
    free_if_heap(tmp_pose.float_slots, 4);
    free_if_heap(tmp_pose.bone_flags, 4);
    free_if_heap(tmp_pose.model_pose, 0x30);
    free_if_heap(tmp_pose.local_pose, 0x30);

    if (sample) {
        g_s5_xray.rag_f5e0_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        g_s5_xray.rag_f5e0_cnt.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.rag_f5e0_blend.fetch_add(1ULL, std::memory_order_relaxed);
    }
}

// Exact Shepperd 3x3 column-major rotation -> unit quaternion matching Havok `0x00449900`.
// `m` points to 3 consecutive 16-byte columns: col c is at m[c*4 + 0..2].
static inline void Mat3ToQuatShepperd(const float* m, float out_q[4]) noexcept {
    const float m00 = m[0], m11 = m[5], m22 = m[10];
    const float tr = m00 + m11 + m22;
    if (tr > 0.0f) {
        const float s   = std::sqrt(tr + 1.0f);
        const float inv = 0.5f / s;
        out_q[0] = (m[6] - m[9]) * inv; // M(2,1) - M(1,2)
        out_q[1] = (m[8] - m[2]) * inv; // M(0,2) - M(2,0)
        out_q[2] = (m[1] - m[4]) * inv; // M(1,0) - M(0,1)
        out_q[3] = 0.5f * s;
        return;
    }
    int i = (m11 > m00) ? 1 : 0;
    if (m22 > m[i * 4 + i]) {
        i = 2;
    }
    static constexpr int kNext[3] = {1, 2, 0};
    const int j = kNext[i];
    const int k = kNext[j];
    const float s   = std::sqrt(m[i * 4 + i] - (m[j * 4 + j] + m[k * 4 + k]) + 1.0f);
    const float inv = 0.5f / s;
    out_q[i] = 0.5f * s;
    out_q[3] = (m[j * 4 + k] - m[k * 4 + j]) * inv;
    out_q[j] = (m[i * 4 + j] + m[j * 4 + i]) * inv;
    out_q[k] = (m[i * 4 + k] + m[k * 4 + i]) * inv;
}

// Float32-exact (`< 4.6e-8 rad` max error on [0, pi/2]) branchless minimax atan2(y, x)
// for `y >= 0, x >= 0` (at least one positive). Replaces libm `std::atan2` across ~250 bones/frame.
static inline float FastAtan2Pos(float y, float x) noexcept {
    const bool swap = (y > x);
    const float a = swap ? x : y;
    const float b = swap ? y : x;
    const float t  = a / b;
    const float t2 = t * t;
    float p = -0.0040540583f;
    p = p * t2 + 0.0218612291f;
    p = p * t2 - 0.0559098870f;
    p = p * t2 + 0.0964200422f;
    p = p * t2 - 0.1390853375f;
    p = p * t2 + 0.1994653642f;
    p = p * t2 - 0.3332985640f;
    p = p * t2 + 0.9999993443f;
    const float r = t * p;
    return swap ? (1.5707963268f - r) : r;
}

// Inline Havok `0x00b68a40` (`applyHardKeyFrame`) core with precomputed `rcp_dt = 1.0f / dt`.
// Returns true if the body was active (`(body.flags & 2) != 0`) and `0x00b68240` was invoked.
static inline bool ApplyHardKeyFrameCore(void* hkp_world_ptr, std::uint32_t body_id,
                                         const float target_pos[4], const float target_q[4],
                                         float rcp_dt, bool opt) noexcept {
    auto* world  = static_cast<std::uint8_t*>(hkp_world_ptr);
    auto* bodies = *reinterpret_cast<std::uint8_t**>(world + 0x20);
    auto* body   = bodies + static_cast<std::int64_t>(static_cast<std::int32_t>(body_id)) * 0x90;

    // `0x00b68240` line `0xb6826a` returns immediately when `(body.flags & 2) == 0`;
    // `0x00b68a40` has zero other side effects, so skipping static/disabled bones is 100% exact.
    if (opt && ((*reinterpret_cast<const std::uint32_t*>(body + 0x40) & 2u) == 0u)) {
        return false;
    }

    auto* motions = *reinterpret_cast<std::uint8_t**>(world + 0xe0);
    const std::int64_t mot_idx = *reinterpret_cast<const std::int32_t*>(body + 0x68);
    const auto* mot_pos = reinterpret_cast<const float*>(motions + (mot_idx << 7));

    // Local COM offset is packed in the w-lanes of body->m_transform columns 0, 1, 2.
    const auto* bmat = reinterpret_cast<const float*>(body);
    const float lx = bmat[3];
    const float ly = bmat[7];
    const float lz = bmat[11];

    // Rotate local COM offset by target_q: 2 * ((w^2 - 0.5)*v + dot(q.xyz, v)*q.xyz + w*(q.xyz x v)).
    const float qx = target_q[0], qy = target_q[1], qz = target_q[2], qw = target_q[3];
    const float w2m = qw * qw - 0.5f;
    const float ql  = qx * lx + qy * ly + qz * lz;
    const float cx  = qy * lz - qz * ly;
    const float cy  = qz * lx - qx * lz;
    const float cz  = qx * ly - qy * lx;
    const float rx  = 2.0f * (w2m * lx + ql * qx + qw * cx);
    const float ry  = 2.0f * (w2m * ly + ql * qy + qw * cy);
    const float rz  = 2.0f * (w2m * lz + ql * qz + qw * cz);

    alignas(16) float lin_vel[4] = {
        (rx + target_pos[0] - mot_pos[0]) * rcp_dt,
        (ry + target_pos[1] - mot_pos[1]) * rcp_dt,
        (rz + target_pos[2] - mot_pos[2]) * rcp_dt,
        0.0f,
    };

    // Convert current body 3x3 rotation to quaternion and compute delta dq = target_q * conj(cur_q).
    float cur_q[4];
    Mat3ToQuatShepperd(bmat, cur_q);
    const float bx = cur_q[0], by = cur_q[1], bz = cur_q[2], bw = cur_q[3];
    float dqx = bw * qx - qw * bx + (by * qz - bz * qy);
    float dqy = bw * qy - qw * by + (bz * qx - bx * qz);
    float dqz = bw * qz - qw * bz + (bx * qy - by * qx);
    float dqw = qx * bx + qy * by + qz * bz + qw * bw;

    const float dq_len2 = dqx * dqx + dqy * dqy + dqz * dqz + dqw * dqw;
    if (dq_len2 > 0.0f) {
        const float inv_n = 1.0f / std::sqrt(dq_len2);
        dqx *= inv_n;
        dqy *= inv_n;
        dqz *= inv_n;
        dqw *= inv_n;
    } else {
        dqx = dqy = dqz = dqw = 0.0f;
    }

    alignas(16) float ang_vel[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float v_len2 = dqx * dqx + dqy * dqy + dqz * dqz;
    if (v_len2 > 1.4210854715202004e-14f) {
        const float v_len = std::sqrt(v_len2);
        float angle = 2.0f * FastAtan2Pos(v_len, std::fabs(dqw));
        if (angle < 1.7453292457503267e-05f) {
            angle = 0.0f;
        }
        const float sign  = (dqw < 0.0f) ? -1.0f : 1.0f;
        const float scale = sign * (angle * rcp_dt) / v_len;
        ang_vel[0] = dqx * scale;
        ang_vel[1] = dqy * scale;
        ang_vel[2] = dqz * scale;
    }

    ResolveFn<void (PS4_SYSV_ABI*)(void*, std::uint32_t, const void*, const void*)>(0x00b68240ULL)(
        hkp_world_ptr, body_id, lin_vel, ang_vel);
    return true;
}

// ============================================================================
// [194] 0x00b68a40 (879 B) — HkPhysics::ApplyHardKeyFrame
// Exact 1:1 port of `0x00b68a40..0x00b68dae`.
// Mode 2 (opt): skips static/disabled bodies (`(body.flags & 2) == 0`) up front
// and inlines `Mat3ToQuatShepperd` + minimax `FastAtan2Pos` angle-axis velocity
// math before calling `0x00b68240` (`setLinearAndAngularVelocity`).
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkPhysics_ApplyHardKeyFrame(void* hkp_world, std::uint32_t body_id,
                                                         const void* target_pos,
                                                         const void* target_quat,
                                                         float dt) noexcept {
    ApplyHardKeyFrameCore(hkp_world, body_id, static_cast<const float*>(target_pos),
                          static_cast<const float*>(target_quat), 1.0f / dt, NativeOptActive());
}

// ============================================================================
// [193] 0x0180f450 (385 B) — SprjRagdoll::DriveKeyframed
// Exact 1:1 port of `0x180f450..0x180f5d0`.
// Mode 2 (opt):
//   - Hoists invariant `hkpWorld*`, bone-map pointers, and `rcp_dt = 1 / dt`.
//   - Converts orthonormal `world_from_model` 3x3 rotation to `q_w` ONCE per
//     character instead of `quat->mat3 + mat4x3*mat4x3 + mat3->quat` per bone
//     (eliminating 3 Havok calls/bone + 2 more inside `ApplyHardKeyFrame`).
//   - Immediately skips bones whose rigid body has `(body.flags & 2) == 0`.
// ============================================================================
void PS4_SYSV_ABI GameEngine_SprjRagdoll_DriveKeyframed(void* ragdoll_ptr, void* world_from_model,
                                                        void* bone_pose, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(ragdoll_ptr);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.wcm_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;

    const std::uint32_t fl = (static_cast<std::int8_t>(self[0xdc]) <= 0) ? 1u : 0u;
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t)>(0x006b3e40ULL)(
        *reinterpret_cast<void**>(self + 0x30), bone_pose, *reinterpret_cast<void**>(self + 0x88),
        fl);
    const std::uint64_t t1 = sample ? NowNs() : 0ULL;

    void* model_arr = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x006c4f00ULL)(
        *reinterpret_cast<void**>(self + 0x88));
    const std::uint64_t t2 = sample ? NowNs() : 0ULL;

    std::uint64_t skip_cnt = 0ULL;
    std::uint64_t act_cnt = 0ULL;

    auto* rag_inst = *reinterpret_cast<std::uint8_t**>(self + 0x38);
    auto* skel     = *reinterpret_cast<std::uint8_t**>(rag_inst + 0x40);
    const std::int32_t n_bones = *reinterpret_cast<const std::int32_t*>(skel + 0x30);
    if (n_bones > 0) {
        auto* hk_mgr = *GuestPtr<std::uint8_t*>(0x0553d700ULL);
        void* hkp_world = *reinterpret_cast<void**>(
            (*reinterpret_cast<std::uint8_t**>(hk_mgr + 0x28)) + 0x08);
        const auto* bone_to_rb = *reinterpret_cast<const std::int32_t**>(rag_inst + 0x48);
        const auto* rb_ids     = *reinterpret_cast<const std::uint32_t**>(rag_inst + 0x20);
        const auto* pose_data  = *reinterpret_cast<const std::uint8_t**>(model_arr);
        const auto* wm         = static_cast<const float*>(world_from_model);

        bool ortho_fast = false;
        float qw[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        if (opt) {
            const float l0 = wm[0] * wm[0] + wm[1] * wm[1] + wm[2] * wm[2];
            const float l1 = wm[4] * wm[4] + wm[5] * wm[5] + wm[6] * wm[6];
            const float l2 = wm[8] * wm[8] + wm[9] * wm[9] + wm[10] * wm[10];
            const float d01 = wm[0] * wm[4] + wm[1] * wm[5] + wm[2] * wm[6];
            const float d02 = wm[0] * wm[8] + wm[1] * wm[9] + wm[2] * wm[10];
            const float d12 = wm[4] * wm[8] + wm[5] * wm[9] + wm[6] * wm[10];
            if (std::fabs(l0 - 1.0f) < 1e-3f && std::fabs(l1 - 1.0f) < 1e-3f &&
                std::fabs(l2 - 1.0f) < 1e-3f && std::fabs(d01) < 1e-3f &&
                std::fabs(d02) < 1e-3f && std::fabs(d12) < 1e-3f) {
                Mat3ToQuatShepperd(wm, qw);
                ortho_fast = true;
            }
        }

        if (ortho_fast) {
            const float rcp_dt = 1.0f / dt;
            auto* bodies = *reinterpret_cast<std::uint8_t**>(
                static_cast<std::uint8_t*>(hkp_world) + 0x20);
            for (std::int32_t i = 0; i < n_bones; ++i) {
                const std::int32_t rb_idx = bone_to_rb[i];
                if (rb_idx == -1) {
                    continue;
                }
                const std::uint32_t body_id = rb_ids[rb_idx];
                if (body_id == 0x7fffffffu) {
                    continue;
                }
                const auto* body = bodies + static_cast<std::int64_t>(
                                                static_cast<std::int32_t>(body_id)) * 0x90;
                if ((*reinterpret_cast<const std::uint32_t*>(body + 0x40) & 2u) == 0u) {
                    ++skip_cnt;
                    continue;
                }
                ++act_cnt;
                const auto* xf = reinterpret_cast<const float*>(
                    pose_data + static_cast<std::size_t>(i) * 0x30u);
                const float px = xf[0], py = xf[1], pz = xf[2];
                alignas(16) float wpos[4] = {
                    wm[0] * px + wm[4] * py + wm[8]  * pz + wm[12],
                    wm[1] * px + wm[5] * py + wm[9]  * pz + wm[13],
                    wm[2] * px + wm[6] * py + wm[10] * pz + wm[14],
                    wm[3] * px + wm[7] * py + wm[11] * pz + wm[15],
                };
                const float bx = xf[4], by = xf[5], bz = xf[6], bw = xf[7];
                alignas(16) float wquat[4] = {
                    qw[3] * bx + qw[0] * bw + qw[1] * bz - qw[2] * by,
                    qw[3] * by - qw[0] * bz + qw[1] * bw + qw[2] * bx,
                    qw[3] * bz + qw[0] * by - qw[1] * bx + qw[2] * bw,
                    qw[3] * bw - qw[0] * bx - qw[1] * by - qw[2] * bz,
                };
                ApplyHardKeyFrameCore(hkp_world, body_id, wpos, wquat, rcp_dt, true);
            }
        } else {
            auto fn_429b00 = ResolveFn<void (PS4_SYSV_ABI*)(void*, const void*)>(0x00429b00ULL);
            auto fn_43b9f0 = ResolveFn<void (PS4_SYSV_ABI*)(void*, const void*, const void*)>(
                0x0043b9f0ULL);
            auto fn_449900 = ResolveFn<void (PS4_SYSV_ABI*)(void*, const void*)>(0x00449900ULL);
            auto fn_b68a40 = ResolveFn<void (PS4_SYSV_ABI*)(void*, std::uint32_t, const void*,
                                                            const void*, float)>(0x00b68a40ULL);
            for (std::int32_t i = 0; i < n_bones; ++i) {
                rag_inst   = *reinterpret_cast<std::uint8_t**>(self + 0x38);
                bone_to_rb = *reinterpret_cast<const std::int32_t**>(rag_inst + 0x48);
                rb_ids     = *reinterpret_cast<const std::uint32_t**>(rag_inst + 0x20);
                pose_data  = *reinterpret_cast<const std::uint8_t**>(model_arr);
                const std::int32_t rb_idx = bone_to_rb[i];
                if (rb_idx == -1) {
                    continue;
                }
                const std::uint32_t body_id = rb_ids[rb_idx];
                if (body_id == 0x7fffffffu) {
                    continue;
                }
                ++act_cnt;
                const std::uint8_t* xform = pose_data + static_cast<std::size_t>(i) * 0x30u;
                alignas(16) std::uint8_t mat3x4[0x40];
                alignas(16) std::uint8_t rot_q[0x10];
                std::memcpy(mat3x4 + 0x30, xform, 0x10u);
                fn_429b00(mat3x4, xform + 0x10);
                fn_43b9f0(mat3x4, world_from_model, mat3x4);
                hk_mgr = *GuestPtr<std::uint8_t*>(0x0553d700ULL);
                hkp_world = *reinterpret_cast<void**>(
                    (*reinterpret_cast<std::uint8_t**>(hk_mgr + 0x28)) + 0x08);
                fn_449900(rot_q, mat3x4);
                fn_b68a40(hkp_world, body_id, mat3x4 + 0x30, rot_q, dt);
            }
        }
    }

    if (sample) {
        const std::uint64_t t3 = NowNs();
        g_s5_xray.rag_f450_ns.fetch_add(t3 - t0, std::memory_order_relaxed);
        g_s5_xray.rag_f450_cnt.fetch_add(1ULL, std::memory_order_relaxed);
        g_s5_xray.rag_f450_map_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        g_s5_xray.rag_f450_syn_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
        g_s5_xray.rag_f450_lp_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
        g_s5_xray.rag_f450_skip.fetch_add(skip_cnt, std::memory_order_relaxed);
        g_s5_xray.rag_f450_act.fetch_add(act_cnt, std::memory_order_relaxed);
    }
}

} // extern "C"

} // namespace BbGameEngine

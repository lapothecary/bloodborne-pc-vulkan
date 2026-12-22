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
                const float ch_dt = *reinterpret_cast<const float*>(ch + 0xd8);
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
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x012f0f90ULL)(g3, step_arg);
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

// ============================================================================
// [79] 0x012ebca0 (67 B) — EmevdCondGroup_Eval (vtable 0x531c970 +0x00)
// ============================================================================
void PS4_SYSV_ABI GameEngine_EmevdCondGroup_Eval(void* grp_ptr, void* step_arg, void* ev) noexcept {
    auto* grp = static_cast<std::uint8_t*>(grp_ptr);
    const bool opt = NativeOptActive();
    const bool sample = g_s5_xray.lua_sample_active;
    const std::uintptr_t vt_eflag_cond = ResolveVma(0x0532cbf0ULL);
    const std::uintptr_t vt_cgroup_cond = ResolveVma(0x0532ca70ULL);
    const std::uintptr_t vt_estate_cond = ResolveVma(0x0532c970ULL);
    const std::uintptr_t vt_cact_cond = ResolveVma(0x0532c470ULL);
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
            if (vt == vt_eflag_cond) {
                GameEngine_EmevdCond_EventFlag_Eval(c, step_arg, ev);
            } else if (vt == vt_cgroup_cond) {
                GameEngine_EmevdCond_CondGroup_Eval(c, step_arg, ev);
            } else if (vt == vt_estate_cond) {
                GameEngine_EmevdCond_EntityState_Eval(c, step_arg, ev);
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
// exact Barrett multiply-shift for `divisor == 1000`. Intentionally performs
// NO cross-call `block_id -> block_base` pointer caching: Bloodborne rebinds
// `m29` Chalice Altar blocks (`0x013b89b0` `SelectChaliceAltar`) and `kind == 2`
// external blocks (`0x013bb590`, `0x013bc3a0`, `0x013b6540`) via `erase(key)` +
// `insert(key, new_val)`, leaving `(sentinel, root, map_size, flat_base, divisor)`
// unchanged so any block-pointer cache leaks completed Chalice Altar #1 flags
// onto freshly created Chalice Altar #2+ dungeons.
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_EventFlagMan_GetFlag(void* /*self_unused*/, std::int32_t flag_id) noexcept {
    if (BbCheats::ShouldSpoofEventFlag(flag_id)) [[unlikely]] {
        return 1u;
    }
    auto* mgr = *GuestPtr<std::uint8_t*>(0x0553b100ULL);
    if (!mgr) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(0x0493b369ULL), 0xb1,
            GuestPtr<void>(0x0493b3bdULL),
            GuestPtr<void>(0x0493b19aULL));
        mgr = *GuestPtr<std::uint8_t*>(0x0553b100ULL);
    }
    if (g_s5_xray.lua_sample_active) [[unlikely]] {
        g_s5_xray.eflag_total.fetch_add(1ULL, std::memory_order_relaxed);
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

    const std::uint32_t rel = static_cast<std::uint32_t>(entity_id - 0x2710);
    if (rel >= 0x1000u) {
        using LookupHandleFn = std::int32_t(PS4_SYSV_ABI*)(void*, std::int32_t);
        const std::int32_t h = ResolveFn<LookupHandleFn>(0x0191a440ULL)(world, entity_id);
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
        if (const char* env = std::getenv("BB_HAVOK_EXTRA_WORKERS")) {
            extra = std::atoi(env);
        }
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
void PS4_SYSV_ABI GameEngine_DLTaskWorkerPool_FlushAndWake(void* pool_ptr) noexcept {
    auto* pool = static_cast<std::uint8_t*>(pool_ptr);
    const bool opt = NativeOptActive();

    bool sync_help = false;
    std::uint64_t q_hint = 0ULL;
    std::uint64_t max_wakes = ~0ULL;

    if (opt && g_ge_image_base != 0) {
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

    if (sync_help) {
        std::uint64_t helped = 0ULL;
        if (q_hint == 1ULL) {
            if (GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(pool) != 0u) {
                ++helped;
            }
        } else {
            while (GameEngine_DLTaskWorkerPool_PopAndExecuteOneTask(pool) != 0u) {
                ++helped;
            }
        }
        if (deep && helped != 0ULL) {
            g_s5_xray.dlpool_main_helped.fetch_add(helped, std::memory_order_relaxed);
        }
    }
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

} // extern "C"

} // namespace BbGameEngine

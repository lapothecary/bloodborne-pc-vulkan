// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_havok.cpp
//
// Module 04 (`04_ClothAndHavokWorld`) — Stage 4 Batch 1 (7 functions, 713 B):
//   Exact 1:1 C++20 decompilation of Bloodborne's Havok Cloth task-group glue.
//   In Mode 2 (`NativeOpt`), `ClothMgr_Pre` detects Fixed-30 interpolated frames
//   (11 out of 12 frames at 350 FPS, where `HookClothFixed30` only performs fast
//   rigid pose interpolation with zero physics solver work) and routes `0xfd5440`
//   through Havok's built-in single-threaded path (`[cloth_world+0x30] = 0` ->
//   `hclWorld::stepSingleThreaded 0x769190`). This eliminates per-frame `hkJobQueue`
//   dispatch, 4× `HavokWorkerThread` wakeups, and `0.066 ms` of `waitForCompletion()`
//   OS futex sleep in `Post_ClothManager`, while keeping 100% multithreaded physics
//   on every real 30 Hz simulation tick.
// ============================================================================

#include "game_engine/game_engine_havok.h"

#include <atomic>
#include <chrono>
#include <cstdint>

#include "bbport_frame_rate.h"
#include "game_engine/game_engine_runtime.h"

namespace BbGameEngine {

namespace {

constexpr std::uintptr_t kVmaSingletonHavokMan  = 0x5540218ULL;
constexpr std::uintptr_t kVmaSingletonClothMgr  = 0x54b46f0ULL;
constexpr std::uintptr_t kVmaSingletonHwGrid    = 0x553b168ULL;
constexpr std::uintptr_t kVmaTlsHkThreadMemGot  = 0x53e40f8ULL;

constexpr std::uintptr_t kVmaStrFD4SingletonH   = 0x493b369ULL;
constexpr std::uintptr_t kVmaStrSingletonMsg    = 0x493b3bdULL;
constexpr std::uintptr_t kVmaStrHavokManName    = 0x4935c67ULL;
constexpr std::uintptr_t kVmaStrClothMgrName    = 0x4935c71ULL;

using LogErr4Fn = void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*);
using VoidFn    = void (PS4_SYSV_ABI*)(void*);

struct Stage4ClothXRayState {
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> pre_ns{0};
    std::atomic<std::uint64_t> post_ns{0};
    std::atomic<std::uint64_t> wait_ns{0};
    std::atomic<std::uint64_t> st_frames{0};
    std::atomic<std::uint64_t> mt_frames{0};
    std::uint64_t tick = 0;
    bool sample_active = false;

    std::atomic<std::uint64_t> hw_calls{0};
    std::atomic<std::uint64_t> hw_samples{0};
    std::atomic<std::uint64_t> hw_17fd_ns{0};
    std::atomic<std::uint64_t> hw_1806_ns{0};
    std::atomic<std::uint64_t> hw_disp_ns{0};
    std::atomic<std::uint64_t> hw_1e42_ns{0};
    std::atomic<std::uint64_t> hw_b5a2_ns{0};
    std::atomic<std::uint64_t> hw_b5b1_ns{0};
};

Stage4ClothXRayState g_s4_xray{};

[[gnu::always_inline]] inline std::uint8_t* GetSingleton(std::uintptr_t ptr_vma,
                                                         std::uintptr_t name_vma) noexcept {
    auto** slot = GuestPtr<std::uint8_t*>(ptr_vma);
    auto* obj = *slot;
    if (!obj) {
        ResolveFn<LogErr4Fn>(0x20b55b0ULL)(
            GuestPtr<void>(kVmaStrFD4SingletonH), 0xb1,
            GuestPtr<void>(kVmaStrSingletonMsg), GuestPtr<void>(name_vma));
        obj = *slot;
    }
    return obj;
}

} // namespace

Stage4ClothXRaySnapshot ConsumeStage4ClothXRaySnapshot() noexcept {
    Stage4ClothXRaySnapshot s{};
    s.samples = g_s4_xray.samples.exchange(0, std::memory_order_relaxed);
    s.pre_ns = g_s4_xray.pre_ns.exchange(0, std::memory_order_relaxed);
    s.post_ns = g_s4_xray.post_ns.exchange(0, std::memory_order_relaxed);
    s.wait_ns = g_s4_xray.wait_ns.exchange(0, std::memory_order_relaxed);
    s.st_frames = g_s4_xray.st_frames.exchange(0, std::memory_order_relaxed);
    s.mt_frames = g_s4_xray.mt_frames.exchange(0, std::memory_order_relaxed);
    s.hw_samples = g_s4_xray.hw_samples.exchange(0, std::memory_order_relaxed);
    s.hw_17fd_ns = g_s4_xray.hw_17fd_ns.exchange(0, std::memory_order_relaxed);
    s.hw_1806_ns = g_s4_xray.hw_1806_ns.exchange(0, std::memory_order_relaxed);
    s.hw_disp_ns = g_s4_xray.hw_disp_ns.exchange(0, std::memory_order_relaxed);
    s.hw_1e42_ns = g_s4_xray.hw_1e42_ns.exchange(0, std::memory_order_relaxed);
    s.hw_b5a2_ns = g_s4_xray.hw_b5a2_ns.exchange(0, std::memory_order_relaxed);
    s.hw_b5b1_ns = g_s4_xray.hw_b5b1_ns.exchange(0, std::memory_order_relaxed);
    return s;
}

extern "C" {

// ============================================================================
// [29] 0x17f9d90 (135 B) — HavokClothUpdate_Pre_ClothManager
// ============================================================================
void PS4_SYSV_ABI GameEngine_HavokCloth_PreCM(void* /*task*/, void* step_arg) noexcept {
    auto* hk_man = GetSingleton(kVmaSingletonHavokMan, kVmaStrHavokManName);
    if (hk_man[0x40] != 0u) {
        return;
    }
    auto* cloth_mgr = GetSingleton(kVmaSingletonClothMgr, kVmaStrClothMgrName);
    const bool sample = DeepXRayEnabled() && ((g_s4_xray.tick++ & 63ULL) == 0ULL);
    g_s4_xray.sample_active = sample;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    if (NativeOptActive()) {
        GameEngine_ClothMgr_Pre(cloth_mgr, step_arg);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x0fd3520ULL)(cloth_mgr, step_arg);
    }
    if (sample) {
        g_s4_xray.pre_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [30] 0x17f9e20 (129 B) — HavokClothUpdate_Post_ClothManager
// ============================================================================
void PS4_SYSV_ABI GameEngine_HavokCloth_PostCM(void* /*task*/, void* /*step_arg*/) noexcept {
    auto* hk_man = GetSingleton(kVmaSingletonHavokMan, kVmaStrHavokManName);
    const bool sample = g_s4_xray.sample_active;
    if (hk_man[0x40] == 0u) {
        auto* cloth_mgr = GetSingleton(kVmaSingletonClothMgr, kVmaStrClothMgrName);
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        if (NativeOptActive()) {
            GameEngine_ClothMgr_Post(cloth_mgr);
        } else {
            ResolveFn<VoidFn>(0x0fd3580ULL)(cloth_mgr);
        }
        if (sample) {
            g_s4_xray.post_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s4_xray.samples.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_s4_xray.sample_active = false;
    hk_man[0x40] = 0u;
}

// ============================================================================
// [31] 0x17f9f00 (90 B) — HavokClothVertexUpdateFinishWait
// ============================================================================
void PS4_SYSV_ABI GameEngine_HavokCloth_FinishWait(void* /*task*/, void* /*step_arg*/) noexcept {
    auto* hk_man = GetSingleton(kVmaSingletonHavokMan, kVmaStrHavokManName);
    void* sub8 = *reinterpret_cast<void**>(hk_man + 0x08);
    if (!sub8) {
        return;
    }
    const bool sample = g_s4_xray.sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    ResolveFn<VoidFn>(0x1e3ec00ULL)(sub8);
    ResolveFn<VoidFn>(0x1e3ed90ULL)(sub8);
    if (sample) {
        g_s4_xray.wait_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
}

// ============================================================================
// [63] 0x17f99d0 (780 B) — HavokWorldUpdate_Pre (FR-handled 0x17f9b71 LiveDt)
// ============================================================================
void PS4_SYSV_ABI GameEngine_HavokWorldUpdate_Pre(void* havok_man) noexcept {
    auto* r13 = static_cast<std::uint8_t*>(havok_man);
    const bool sample =
        DeepXRayEnabled() &&
        ((g_s4_xray.hw_calls.fetch_add(1ULL, std::memory_order_relaxed) & 63ULL) == 0ULL);
    const std::uint8_t paused = r13[0x30];

    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    if (void* p260 = *reinterpret_cast<void**>(r13 + 0x260)) {
        ResolveFn<VoidFn>(0x17fd220ULL)(p260);
    }
    const std::uint64_t t1 = sample ? NowNs() : 0ULL;

    if (void* p28 = *reinterpret_cast<void**>(r13 + 0x28)) {
        if (auto* grid = *GuestPtr<std::uint8_t*>(kVmaSingletonHwGrid)) {
            const std::int32_t raw_cnt = *reinterpret_cast<const std::int32_t*>(grid + 0x30);
            *reinterpret_cast<std::int32_t*>(grid + 0x34) = raw_cnt;
            *reinterpret_cast<std::int32_t*>(grid + 0x30) = 0;
            const std::int32_t div200 = raw_cnt / 200;
            if (*reinterpret_cast<const std::int32_t*>(grid + 0x38) != div200) {
                *reinterpret_cast<std::int32_t*>(grid + 0x38) = div200;
                if (static_cast<std::uint32_t>(raw_cnt + 199) >= 399u) {
                    const std::int32_t outer_n = *reinterpret_cast<const std::int32_t*>(grid + 0x20);
                    if (outer_n > 0 && raw_cnt >= 200) {
                        auto fn_15a5 = ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t)>(0x15a5fc0ULL);
                        for (std::int32_t i = 0; i < outer_n; ++i) {
                            auto* arr = *reinterpret_cast<std::uint8_t**>(grid + 0x28);
                            auto* row = arr + static_cast<std::size_t>(i) * 0x1f8u;
                            const std::int32_t inner_n = *reinterpret_cast<const std::int32_t*>(row + 0xc8);
                            for (std::int32_t j = 0; j < inner_n; ++j) {
                                auto* elem = *reinterpret_cast<std::uint8_t**>(row + 0xd0) +
                                             static_cast<std::size_t>(j) * 0x2e0u;
                                fn_15a5(elem, div200);
                            }
                        }
                    }
                }
            }
        }
        ResolveFn<VoidFn>(0x1806e90ULL)(p28);
    }
    const std::uint64_t t2 = sample ? NowNs() : 0ULL;

    std::uint64_t disp_ns = 0ULL;
    std::uint64_t s1e42_ns = 0ULL;
    std::uint64_t b5a2_ns = 0ULL;
    std::uint64_t b5b1_ns = 0ULL;

    if (paused != 0u) {
        if (auto* p28 = *reinterpret_cast<std::uint8_t**>(r13 + 0x28)) {
            ResolveFn<VoidFn>(0x0b50410ULL)(*reinterpret_cast<std::uint8_t**>(p28 + 0x08) + 0xd8);
        }
    } else if (r13[0x26c] != 0u) {
        void* pool = *reinterpret_cast<void**>(r13 + 0x70);
        if (pool != nullptr && *reinterpret_cast<void**>(r13 + 0x28) != nullptr) {
            struct alignas(8) HkpStepInfo {
                float dt;
                std::uint32_t pad0;
                std::uint64_t world_c8;
                std::int32_t num_threads;
                std::uint32_t pad1;
            };
            // Mirrors `bbport_frame_rate.cpp` HookFixedStep(0x17f9b71, -0x48) -> live->dt.
            HkpStepInfo info{};
            info.dt = BbFrameRate::LiveDt();
            info.world_c8 = *reinterpret_cast<const std::uint64_t*>(r13 + 0xc8);
            auto* pvtbl = *reinterpret_cast<void***>(pool);
            using GetNumThrFn = std::int32_t (PS4_SYSV_ABI*)(void*);
            info.num_threads = reinterpret_cast<GetNumThrFn>(pvtbl[0x48 / 8])(pool) + 1;

            auto* job_queue = *reinterpret_cast<std::uint8_t**>(r13 + 0x68);
            void* mtx = job_queue + 0x88;
            auto fn_trylock = ResolveFn<int (PS4_SYSV_ABI*)(void*)>(0x2bbe7e8ULL);
            auto fn_lock    = ResolveFn<int (PS4_SYSV_ABI*)(void*)>(0x2bbe598ULL);
            auto fn_unlock  = ResolveFn<int (PS4_SYSV_ABI*)(void*)>(0x2bbe5a8ULL);

            bool locked = false;
            for (std::uint32_t spin = *reinterpret_cast<const std::uint32_t*>(job_queue + 0x90);
                 spin > 0u; --spin) {
                if (fn_trylock(mtx) == 0) {
                    locked = true;
                    break;
                }
                for (int p = 0; p < 10; ++p) {
                    _mm_pause();
                }
            }
            if (!locked) {
                fn_lock(mtx);
            }
            if (job_queue[0xc9] == 0u) {
                job_queue[0xc9] = 1u;
            }
            fn_unlock(mtx);

            const std::uint64_t td0 = sample ? NowNs() : 0ULL;
            void* pool2 = *reinterpret_cast<void**>(r13 + 0x70);
            auto* pvtbl2 = *reinterpret_cast<void***>(pool2);
            using ProcQueueFn = void (PS4_SYSV_ABI*)(void*, void*, int);
            reinterpret_cast<ProcQueueFn>(pvtbl2[0x30 / 8])(
                pool2, *reinterpret_cast<void**>(r13 + 0x68), 2);
            const std::uint64_t td1 = sample ? NowNs() : 0ULL;

            ResolveFn<VoidFn>(0x1e42140ULL)(*reinterpret_cast<void**>(r13 + 0x20));
            const std::uint64_t td2 = sample ? NowNs() : 0ULL;

            std::uint64_t step_handle = 0ULL;
            auto* world_wrap = *reinterpret_cast<std::uint8_t**>(r13 + 0x28);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*)>(0x0b5a2e0ULL)(
                *reinterpret_cast<void**>(world_wrap + 0x08), &info,
                *reinterpret_cast<void**>(r13 + 0x68), &step_handle);
            const std::uint64_t td3 = sample ? NowNs() : 0ULL;

            world_wrap = *reinterpret_cast<std::uint8_t**>(r13 + 0x28);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x0b5b100ULL)(
                *reinterpret_cast<void**>(world_wrap + 0x08), &step_handle,
                *reinterpret_cast<void**>(r13 + 0x68));
            ResolveFn<VoidFn>(0x043b0a0ULL)(*reinterpret_cast<void**>(r13 + 0x68));
            const std::uint64_t td4 = sample ? NowNs() : 0ULL;

            if (sample) {
                disp_ns = td1 - td0;
                s1e42_ns = td2 - td1;
                b5a2_ns = td3 - td2;
                b5b1_ns = td4 - td3;
            }
        }
    }

    if (sample) {
        g_s4_xray.hw_samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s4_xray.hw_17fd_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        g_s4_xray.hw_1806_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
        g_s4_xray.hw_disp_ns.fetch_add(disp_ns, std::memory_order_relaxed);
        g_s4_xray.hw_1e42_ns.fetch_add(s1e42_ns, std::memory_order_relaxed);
        g_s4_xray.hw_b5a2_ns.fetch_add(b5a2_ns, std::memory_order_relaxed);
        g_s4_xray.hw_b5b1_ns.fetch_add(b5b1_ns, std::memory_order_relaxed);
    }
}

// ============================================================================
// [32] 0x159da40 (28 B) — ClothModelIns_Thread
// Original eboot.bin tail-jumps `jmp [rax+0x20]` / `jmp [rax+0x30]` preserving
// caller `rsi` (StepInfo* with dt at +0x8) and remaining SysV argument regs.
// ============================================================================
void PS4_SYSV_ABI GameEngine_ClothModelIns_Thread(void* obj, void* a2, void* a3, void* a4,
                                                  void* a5, void* a6) noexcept {
    using ForwardFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, void*);
    auto* self = static_cast<std::uint8_t*>(obj);
    auto* flag = reinterpret_cast<std::uint32_t*>(self + 0x18);
    auto* vtbl = *reinterpret_cast<void***>(obj);
    if (*flag != 0u) {
        *flag = 0u;
        reinterpret_cast<ForwardFn>(vtbl[0x20 / 8])(obj, a2, a3, a4, a5, a6);
    } else {
        reinterpret_cast<ForwardFn>(vtbl[0x30 / 8])(obj, a2, a3, a4, a5, a6);
    }
}

// ============================================================================
// [33] 0x0fd3520 (87 B) — ClothMgr_Pre
// ============================================================================
void PS4_SYSV_ABI GameEngine_ClothMgr_Pre(void* cloth_mgr, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(cloth_mgr);
    ResolveFn<void (PS4_SYSV_ABI*)(int)>(0x1056eb0ULL)(0);

    if (void* p70 = *reinterpret_cast<void**>(self + 0x70)) {
        ResolveFn<VoidFn>(0x1056c80ULL)(p70);
    }
    if (void* p18 = *reinterpret_cast<void**>(self + 0x18)) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x0fdaac0ULL)(p18, step_arg);
    }
    if (auto* cloth_world = *reinterpret_cast<std::uint8_t**>(self + 0x10)) {
        const float dt = *reinterpret_cast<const float*>(
            static_cast<const std::uint8_t*>(step_arg) + 0x08);
        auto fn_step = ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0fd5440ULL);
        // Live telemetry (`20261209_204054.log`) proved that even on Fixed-30 interpolated
        // frames, non-sim cloth operators (mesh/bone deform & buffer updates across ~25-30
        // cloth instances) take 0.244 ms single-threaded vs 0.11 ms multithreaded across
        // HavokWorkerThreads. Keep multithreaded dispatch active on all frames.
        fn_step(cloth_world, dt);
        if (DeepXRayEnabled()) {
            g_s4_xray.mt_frames.fetch_add(1, std::memory_order_relaxed);
        }
    }

    ResolveFn<void (PS4_SYSV_ABI*)(int)>(0x1056ed0ULL)(0);
    ResolveFn<void (PS4_SYSV_ABI*)()>(0x1056ef0ULL)();
}

// ============================================================================
// [34] 0x0fd3580 (49 B) — ClothMgr_Post
// ============================================================================
void PS4_SYSV_ABI GameEngine_ClothMgr_Post(void* cloth_mgr) noexcept {
    auto* self = static_cast<std::uint8_t*>(cloth_mgr);
    ResolveFn<void (PS4_SYSV_ABI*)(int)>(0x1056eb0ULL)(1);
    if (void* cloth_world = *reinterpret_cast<void**>(self + 0x10)) {
        if (NativeOptActive()) {
            GameEngine_ClothWorld_PostStep(cloth_world);
        } else {
            ResolveFn<VoidFn>(0x0fd55a0ULL)(cloth_world);
        }
    }
    ResolveFn<void (PS4_SYSV_ABI*)(int)>(0x1056ed0ULL)(1);
}

// ============================================================================
// [35] 0x0fd55a0 (195 B) — ClothWorld_PostStep
// ============================================================================
void PS4_SYSV_ABI GameEngine_ClothWorld_PostStep(void* cloth_world) noexcept {
    auto* self = static_cast<std::uint8_t*>(cloth_world);
    const float last_dt = *reinterpret_cast<const float*>(self + 0x144);
    if (!(last_dt > 0.0f)) {
        return;
    }

    if (self[0x141] != 0u) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, int)>(0x0420880ULL)(
            *reinterpret_cast<void**>(self + 0x20), 1);
        void* thread_pool = *reinterpret_cast<void**>(self + 0x28);
        auto* tp_vtbl = *reinterpret_cast<void***>(thread_pool);
        reinterpret_cast<VoidFn>(tp_vtbl[0x40 / 8])(thread_pool);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0769770ULL)(
            *reinterpret_cast<void**>(self + 0x10),
            *reinterpret_cast<const float*>(self + 0x144));
        void* temp_buf = *reinterpret_cast<void**>(self + 0x138);
        auto** tls_hk = GuestTlsSlot<std::uint8_t*>(kVmaTlsHkThreadMemGot);
        void* mem_router = *reinterpret_cast<void**>((*tls_hk) + 0x58);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x0429a90ULL)(mem_router, temp_buf);
    }

    if (self[0x140] != 0u) {
        ResolveFn<VoidFn>(0x076a110ULL)(*reinterpret_cast<void**>(self + 0x10));
        self[0x140] = 0u;
    }

    const std::int32_t gc_interval = *reinterpret_cast<const std::int32_t*>(self + 0x38);
    if (gc_interval != 0) {
        auto* gc_counter = reinterpret_cast<std::int32_t*>(self + 0x34);
        const std::int32_t next_cnt = *gc_counter + 1;
        *gc_counter = next_cnt;
        if (next_cnt >= gc_interval) {
            ResolveFn<VoidFn>(0x0768bb0ULL)(*reinterpret_cast<void**>(self + 0x10));
            *gc_counter = 0;
        }
    }

    *reinterpret_cast<std::uint32_t*>(self + 0x144) = 0u;
}

} // extern "C"

} // namespace BbGameEngine

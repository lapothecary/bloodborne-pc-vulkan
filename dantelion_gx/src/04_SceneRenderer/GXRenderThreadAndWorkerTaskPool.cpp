// ============================================================================
// Bloodborne (CUSA03173 v1.09) - Module 04: SceneRenderer (Tier 8/10 CPU)
// File: GXRenderThreadAndWorkerTaskPool.cpp
// Range: 0x21b6420 .. 0x21b9f40 (51 functions, 14,304 bytes)
// Order: Strict Right-to-Left (0x21b9f40 down to 0x21b6420)
// ============================================================================
// Architectural Subsystem Overview:
//   1. GXDeferredReleaseQueue Constructor & Global Singletons (0x21b9f40 .. 0x21b9b80)
//   2. GXWorkerThreadContext & Work-Stealing Task Execution (0x21b9b50 .. 0x21b8bc0)
//      - Per-worker TLSF arena (384 KB, 64 bins, lzcnt bin indexing)
//      - Work-stealing deque (0xe47a50 / 0xe47ab0 / 0xe47b60 / 0xe47d20)
//      - Worker thread spawn ("GXWorker:%d") and main loop
//   3. GXWorkerTaskPool Lifecycle & Synchronization (0x21b8af0 .. 0x21b8050)
//   4. GXInternalTaskPool & Parallel-For Range Splitting (0x21b7f60 .. 0x21b6d20)
//      - Lock-free local ring buffer + mutex-guarded cross-worker free list
//      - Debug telemetry properties (u"InternalTaskPool", u"pool%d cur/max/free")
//   5. GXRenderThread ("GXRenderThread") & Sorted Run Merger (0x21b6be0 .. 0x21b6420)
// ============================================================================

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

#include "gx_adhoc_opt.h"

extern "C" {
GX_HOST_IMPORT int bb_direct_vk_mt_mode() noexcept;

void (*g_bb_gxpool_event)(uint32_t kind, uint64_t val, uint32_t extra) noexcept = nullptr;
void (*g_bb_gxpool_partask)(uint64_t fn_va, uint64_t cycles, uint32_t worker_id, uint32_t items) noexcept = nullptr;

__attribute__((visibility("hidden"))) GxRuntimeFlags g_gx_runtime_flags{};
__attribute__((visibility("hidden"))) GxAdhocOptCounters g_gx_adhoc_opt_counters{};

__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_runtime_flags_init() noexcept {
    if (__atomic_load_n(&g_gx_runtime_flags.initialized, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    static uint32_t s_init_lock = 0u;
    while (__atomic_exchange_n(&s_init_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        while (__atomic_load_n(&s_init_lock, __ATOMIC_RELAXED) != 0u) {
            __builtin_ia32_pause();
        }
    }
    if (__atomic_load_n(&g_gx_runtime_flags.initialized, __ATOMIC_RELAXED) == 0u) {
        auto parse_mask = [](const char* name) noexcept -> uint32_t {
            const char* env = std::getenv(name);
            if (env && env[0] != '\0') {
                return static_cast<uint32_t>(std::strtoul(env, nullptr, 0));
            }
            return 0xFFFFFFFFu;
        };
        auto parse_default_on = [](const char* name) noexcept -> bool {
            const char* env = std::getenv(name);
            return !(env && env[0] == '0');
        };
        auto parse_default_off = [](const char* name) noexcept -> bool {
            const char* env = std::getenv(name);
            return env != nullptr && env[0] == '1';
        };

        GxRuntimeFlags f{};
        {
            const char* env_en = std::getenv("BB_DIRECT_VULKAN");
            if (env_en && env_en[0] == '0' && env_en[1] == '\0') {
                f.active_mask = 0u;
            } else {
                f.active_mask = parse_mask("BB_DIRECT_VULKAN_MASK");
            }
        }
        f.v1_eff_mask = (f.active_mask & (1u << 0)) ? parse_mask("BB_DIRECT_V1_MASK") : 0u;
        f.v2_eff_mask = (f.active_mask & (1u << 1)) ? parse_mask("BB_DIRECT_V2_MASK") : 0u;
        f.v3_eff_mask = (f.active_mask & (1u << 2)) ? parse_mask("BB_DIRECT_V3_MASK") : 0u;
        f.v4_eff_mask = (f.active_mask & (1u << 3)) ? parse_mask("BB_DIRECT_V4_MASK") : 0u;
        f.v5_eff_mask = (f.active_mask & (1u << 4)) ? parse_mask("BB_DIRECT_V5_MASK") : 0u;
        f.v6_eff_mask = (f.active_mask & (1u << 5)) ? parse_mask("BB_DIRECT_V6_MASK") : 0u;
        f.v7_eff_mask = (f.active_mask & (1u << 6)) ? parse_mask("BB_DIRECT_V7_MASK") : 0u;
        f.native_vk_mask = parse_mask("BB_NATIVE_VK_MASK");

        uint32_t bits = 0u;
        const bool v2_on = (f.active_mask & (1u << 1)) != 0u;
        const bool direct_ring = parse_default_on("BB_DIRECT_RING");
        if (parse_default_off("BB_NATIVE_STREAM")) {
            bits |= kGxFlag_NativeStream;
        }
        if (parse_default_on("BB_SSR_SPD")) {
            bits |= kGxFlag_SsrSpd;
        }
        if (direct_ring) {
            bits |= kGxFlag_DirectRing;
        }
        if (parse_default_off("BB_DRAW_BUNDLE") && direct_ring && v2_on) {
            bits |= kGxFlag_DrawBundle;
        }
        if (parse_default_on("BB_DIRECT_SHADER_BIND") && v2_on) {
            bits |= kGxFlag_DirectShaderBind;
        }
        const bool adhoc_opt = parse_default_on("BB_ADHOC_OPT");
        if (adhoc_opt) {
            bits |= kGxFlag_AdhocOpt;
            if (parse_default_on("BB_ADHOC_DEQUE")) {
                bits |= kGxFlag_AdhocDeque;
            }
            if (parse_default_on("BB_ADHOC_RBTREE")) {
                bits |= kGxFlag_AdhocRbTree;
            }
            if (parse_default_on("BB_ADHOC_TLSF")) {
                bits |= kGxFlag_AdhocTlsf;
            }
            if (parse_default_on("BB_ADHOC_BVH_SPLIT")) {
                bits |= kGxFlag_AdhocBvhSplit;
            }
        }
        if (parse_default_off("BB_KEEP_IDLE_MOTION_BLUR")) {
            bits |= kGxFlag_KeepIdleMotionBlur;
        }
        {
            const char* env_gp = std::getenv("BB_GPARAM_EMPTY_SNAP");
            if (!env_gp || !*env_gp || !(env_gp[0] == '0' && env_gp[1] == '\0')) {
                bits |= kGxFlag_GParamEmptySnap;
            }
        }
        if (parse_default_off("BB_RQ_GUIDED")) {
            bits |= kGxFlag_RqGuided;
        }
        f.bool_bits = bits;

        f.extra_workers_override = -1;
        if (const char* env_ew = std::getenv("BB_GX_EXTRA_WORKERS"); env_ew && env_ew[0] != '\0') {
            const long v = std::strtol(env_ew, nullptr, 10);
            f.extra_workers_override = (v <= 0) ? 0 : ((v > 6) ? 6 : static_cast<int32_t>(v));
        }

        f.gpu_shadow_mdi_mode = 1u;
        if (const char* env_mdi = std::getenv("BB_GPU_SHADOW_MDI"); env_mdi && env_mdi[0] != '\0') {
            const long v = std::strtol(env_mdi, nullptr, 10);
            if (v == 0L) {
                f.gpu_shadow_mdi_mode = 0u;
            } else if (v == 2L) {
                f.gpu_shadow_mdi_mode = 2u;
            } else {
                f.gpu_shadow_mdi_mode = 1u;
            }
        }

        f.gpu_gbuf_mdi_mode = 1u;
        if (const char* env_gbuf = std::getenv("BB_GPU_GBUF_MDI"); env_gbuf && env_gbuf[0] != '\0') {
            const long v = std::strtol(env_gbuf, nullptr, 10);
            if (v == 0L) {
                f.gpu_gbuf_mdi_mode = 0u;
            } else if (v == 2L) {
                f.gpu_gbuf_mdi_mode = 2u;
            } else {
                f.gpu_gbuf_mdi_mode = 1u;
            }
        } else if (const char* env_bl = std::getenv("BB_GPU_BINDLESS");
                   env_bl && env_bl[0] != '\0' && std::strtol(env_bl, nullptr, 10) == 0L) {
            f.gpu_gbuf_mdi_mode = 0u;
        }

        if (const char* env_mt = std::getenv("BB_MT_DIRECT_VK"); env_mt && env_mt[0] != '\0') {
            const long parsed = std::strtol(env_mt, nullptr, 10);
            f.mt_direct_vk_mode = (parsed <= 0) ? 0 : ((parsed >= 2) ? 2 : 1);
        } else {
            f.mt_direct_vk_mode = bb_direct_vk_mt_mode ? bb_direct_vk_mt_mode() : 0;
        }

        uint32_t max_w = 0u;
        if (const char* env_mw = std::getenv("BB_GX_MAX_WORKERS"); env_mw && env_mw[0] != '\0') {
            const long v = std::strtol(env_mw, nullptr, 10);
            if (v >= 1 && v <= 6) {
                max_w = static_cast<uint32_t>(v);
            }
        }
        if (max_w == 0u) {
            uint32_t hw = bb_direct_vk_host_cpu_threads ? bb_direct_vk_host_cpu_threads() : 8u;
            if (hw == 0u) {
                hw = 8u;
            }
            max_w = (hw >= 5u && hw <= 8u) ? 4u : 6u;
        }
        f.gx_max_workers = max_w;

        g_gx_runtime_flags.active_mask = f.active_mask;
        g_gx_runtime_flags.v1_eff_mask = f.v1_eff_mask;
        g_gx_runtime_flags.v2_eff_mask = f.v2_eff_mask;
        g_gx_runtime_flags.v3_eff_mask = f.v3_eff_mask;
        g_gx_runtime_flags.v4_eff_mask = f.v4_eff_mask;
        g_gx_runtime_flags.v5_eff_mask = f.v5_eff_mask;
        g_gx_runtime_flags.v6_eff_mask = f.v6_eff_mask;
        g_gx_runtime_flags.v7_eff_mask = f.v7_eff_mask;
        g_gx_runtime_flags.native_vk_mask = f.native_vk_mask;
        g_gx_runtime_flags.bool_bits = f.bool_bits;
        g_gx_runtime_flags.extra_workers_override = f.extra_workers_override;
        g_gx_runtime_flags.mt_direct_vk_mode = f.mt_direct_vk_mode;
        g_gx_runtime_flags.gx_max_workers = f.gx_max_workers;
        g_gx_runtime_flags.gpu_shadow_mdi_mode = f.gpu_shadow_mdi_mode;
        g_gx_runtime_flags.gpu_gbuf_mdi_mode = f.gpu_gbuf_mdi_mode;
        __atomic_store_n(&g_gx_runtime_flags.initialized, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&s_init_lock, 0u, __ATOMIC_RELEASE);
}

__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_set_auto_extra_workers(uint32_t n) noexcept {
    g_gx_adhoc_opt_counters.auto_extra_workers.store((n > 6u) ? 6u : n, std::memory_order_relaxed);
}

__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_set_telemetry_enabled(uint8_t enabled) noexcept {
    g_gx_adhoc_opt_counters.telemetry_enabled.store(enabled ? 1u : 0u, std::memory_order_relaxed);
}

__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_set_xray_recorder(
    GxAdhocOptCounters::XRayRecordFn fn) noexcept {
    g_gx_adhoc_opt_counters.xray_record_fn.store(fn, std::memory_order_release);
}

__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_snapshot(uint64_t* out9) noexcept {
    if (!out9) {
        return;
    }
    uint64_t s_cull = 0, s_skin = 0, s_ident = 0, s_deque = 0, s_extraw = 0, s_rb = 0, s_tlsf = 0;
    for (uint32_t i = 0; i < GxAdhocOptCounters::kShards; ++i) {
        const auto& sh = g_gx_adhoc_opt_counters.shards[i];
        s_cull   += sh.frustum_avx2_calls.load(std::memory_order_relaxed);
        s_skin   += sh.skin_avx2_bones.load(std::memory_order_relaxed);
        s_ident  += sh.skin_ident_skips.load(std::memory_order_relaxed);
        s_deque  += sh.deque_fast_ops.load(std::memory_order_relaxed);
        s_extraw += sh.extra_worker_tasks.load(std::memory_order_relaxed);
        s_rb     += sh.rbtree_linear_iters.load(std::memory_order_relaxed);
        s_tlsf   += sh.tlsf_294_hits.load(std::memory_order_relaxed);
    }
    out9[0] = gx_adhoc_opt::Enabled() ? 1ULL : 0ULL;
    out9[1] = s_cull;
    out9[2] = s_skin;
    out9[3] = s_ident;
    out9[4] = s_deque;
    out9[5] = s_extraw;
    out9[6] = s_rb;
    out9[7] = (static_cast<uint64_t>(g_gx_adhoc_opt_counters.extra_workers.load(std::memory_order_relaxed)) << 32) |
              static_cast<uint64_t>(g_gx_adhoc_opt_counters.active_workers.load(std::memory_order_relaxed));
    out9[8] = s_tlsf;
}
}

namespace {

inline uint8_t* gx_read_fs_base() noexcept {
    uint8_t* base = reinterpret_cast<uint8_t*>(gx_guest_tls_base());
    return base;
}

using FnVoidPtr = void (*)(void*);
using FnVoidPtrU32 = void (*)(void*, uint32_t);
using FnBoolPtrPtr = bool (*)(void*, void*);
using FnIntPtr = int32_t (*)(void*);
using FnU64Void = uint64_t (*)();
using FnPtrVoid = void* (*)();
using FnPtrPtr = void* (*)(void*);
using FnVoidPtrInt = void (*)(void*, int32_t);
using FnIntPtrU32 = int32_t (*)(void*, uint32_t);

// Adaptive RDTSC-gated spin backoff for GXWorkerTaskPool barriers and short spinlocks:
// - Fast path (< 4096 pauses, ~40-60 us): pure _mm_pause(), zero RDTSC and zero syscalls.
// - Medium path (< ~2 ms / 6M TSC ticks): stays in user space so normal 0.2-1.5 ms GXWorker
//   batches on 6-core CPUs never call SwitchToThread() and hand main's core to background apps.
// - Stall path (>= ~2 ms): arms >10 ms GX-WAIT cycle-count diagnostics on main-thread barriers
//   (site_id != 0) and yields every 64 pauses so a genuinely preempted worker is never starved.
inline uint32_t CachedHostCpuThreads() noexcept {
    static std::atomic<uint32_t> s_hw_cpus{0u};
    uint32_t hw = s_hw_cpus.load(std::memory_order_relaxed);
    if (hw == 0u) [[unlikely]] {
        hw = bb_direct_vk_host_cpu_threads();
        if (hw == 0u) {
            hw = 8u;
        }
        s_hw_cpus.store(hw, std::memory_order_relaxed);
    }
    return hw;
}

// Per-worker round-robin steal victim cursor (cache-line isolated per worker, zero rdtsc/div).
alignas(64) static uint32_t g_gx_steal_cursor[32u * 16u]{};

struct GxSpinState {
    uint32_t spins = 0u;
    uint32_t diag_armed = 0u;
    uint64_t t0_cyc = 0ULL;

    inline void Step(uint32_t site_id = 0u) noexcept {
        ++spins;
        // On <= 8-thread CPUs (6c/6t i5-8400, 4c/8t Steam Deck, 8c/8t), yield after ~256 pauses
        // (~3-5 us) instead of holding a core hostage for 2 ms (6M TSC cycles) while starving
        // preempted GXWorkers or DrawPipe threads.
        if (CachedHostCpuThreads() <= 8u) {
            if (spins < 256u) {
                _mm_pause();
                return;
            }
            if ((spins & 63u) == 0u) {
                __gx_sysv_yield();
            } else {
                _mm_pause();
            }
            return;
        }
        if (spins < 4096u) {
            _mm_pause();
            return;
        }
        if (t0_cyc == 0ULL) {
            t0_cyc = __rdtsc();
            _mm_pause();
            return;
        }
        if (diag_armed == 0u) {
            if ((spins & 255u) == 0u && (__rdtsc() - t0_cyc) >= 6'000'000ULL) {
                diag_armed = 1u;
                if (site_id != 0u) {
                    __gx_sysv_gx_wait_diag(0u, site_id, 0ULL);
                }
                __gx_sysv_yield();
                return;
            }
            _mm_pause();
            return;
        }
        if ((spins & 63u) == 0u) {
            __gx_sysv_yield();
        } else {
            _mm_pause();
        }
    }

    inline void Finish(uint32_t site_id, uint32_t extra_info = 0u) noexcept {
        if (diag_armed != 0u && site_id != 0u) {
            const uint64_t elapsed_cyc = __rdtsc() - t0_cyc;
            __gx_sysv_gx_wait_diag(1u, (site_id << 16u) | (extra_info & 0xFFFFu), elapsed_cyc);
        }
    }
};

// Per-worker 15ns user-space spin-then-futex wake coordinator for GXWorkerTaskPool.
// Each worker `w` (1..MaxWorkers-1) has its own private `wake_gen` + `acked_gen` + `sleeping`
// cache line so one fast worker can NEVER steal another worker's wakeup token and counts can
// never drift. Uses C++20 `std::atomic::wait`/`notify_one` (Linux FUTEX_PRIVATE / Win32 WaitOnAddress).
struct GxPoolFastWake {
    static constexpr uint32_t MaxWorkers = 16;
    struct alignas(64) WorkerSlot {
        std::atomic<uint32_t> wake_gen{0};
        std::atomic<uint32_t> acked_gen{0};
        std::atomic<uint32_t> sleeping{0};
        uint32_t local_gen = 0;
    };

    alignas(64) std::atomic<void*> pool_ptr{nullptr};
    std::atomic<uint32_t> worker_count{0};
    std::atomic<uint32_t> cached_hw_cpus{0};
    WorkerSlot slots[MaxWorkers]{};

    void Init(void* pool, uint32_t count) noexcept {
        const uint32_t n = (count < MaxWorkers) ? count : MaxWorkers;
        for (uint32_t i = 0; i < MaxWorkers; ++i) {
            slots[i].wake_gen.store(0u, std::memory_order_relaxed);
            slots[i].acked_gen.store(0u, std::memory_order_relaxed);
            slots[i].sleeping.store(0u, std::memory_order_relaxed);
            slots[i].local_gen = 0u;
        }
        worker_count.store(n, std::memory_order_relaxed);
        pool_ptr.store(pool, std::memory_order_release);
    }

    void Shutdown(void* pool) noexcept {
        void* expected = pool;
        pool_ptr.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }

    // Called by worker `w` BEFORE incrementing `pool->idle_counter` (`+0x18`) so any waker that
    // observes `idle_counter` is guaranteed to see `acked_gen == local_gen`.
    void MarkIdle(void* pool, uint32_t worker_id) noexcept {
        if (pool_ptr.load(std::memory_order_acquire) == pool && worker_id > 0 && worker_id < MaxWorkers) {
            auto& s = slots[worker_id];
            s.acked_gen.store(s.local_gen, std::memory_order_release);
        }
    }

    void Signal(void* pool, void* wake_sem, uint32_t wake_cnt, bool force_all = false,
                uint32_t max_worker_id = MaxWorkers) noexcept {
        if (wake_cnt == 0 && !force_all) {
            return;
        }
        if (pool_ptr.load(std::memory_order_acquire) != pool) {
            if (wake_sem != nullptr && wake_cnt != 0) {
                reinterpret_cast<FnVoidPtrInt>(GX_VMA(0x263b0d0ULL))(
                    wake_sem, static_cast<int32_t>(wake_cnt));
            }
            return;
        }
        const uint32_t n = worker_count.load(std::memory_order_relaxed);
        const uint32_t limit = force_all ? n : ((max_worker_id < n) ? max_worker_id : n);
        const auto* shutdown_flag = reinterpret_cast<const volatile uint8_t*>(
            static_cast<const uint8_t*>(pool) + 0x30);
        uint32_t woken = 0;
        uint32_t futex_mask = 0u;
        // Pass 1A: publish all `wake_gen` stores FIRST so spinning CCD-0 workers start
        // executing in ~15 ns before any kernel FUTEX_WAKE syscall is issued for sleeping slots.
        for (uint32_t w = 1u; w < limit && (force_all || woken < wake_cnt); ++w) {
            auto& s = slots[w];
            const uint32_t wg = s.wake_gen.load(std::memory_order_acquire);
            if (force_all || s.acked_gen.load(std::memory_order_acquire) == wg) {
                s.wake_gen.store(wg + 1u, std::memory_order_seq_cst);
                if (s.sleeping.load(std::memory_order_seq_cst) != 0u) {
                    futex_mask |= (1u << w);
                }
                ++woken;
            }
        }
        // Pass 1B: wake any slots that were parked in kernel futex / WaitOnAddress.
        while (futex_mask != 0u) {
            const uint32_t w = static_cast<uint32_t>(__builtin_ctz(futex_mask));
            futex_mask &= (futex_mask - 1u);
            __gx_sysv_notify_one_u32(&slots[w].wake_gen);
        }
        // Pass 2 (defensive): if a worker incremented `idle_counter` slightly out of order, wait
        // briefly for an idle slot until `woken == wake_cnt` (abort cleanly on pool shutdown).
        GxSpinState spin_st{};
        while (!force_all && woken < wake_cnt) {
            if (*shutdown_flag != 0) {
                break;
            }
            uint32_t p2_mask = 0u;
            for (uint32_t w = 1u; w < limit && woken < wake_cnt; ++w) {
                auto& s = slots[w];
                const uint32_t wg = s.wake_gen.load(std::memory_order_acquire);
                if (s.acked_gen.load(std::memory_order_acquire) == wg) {
                    s.wake_gen.store(wg + 1u, std::memory_order_seq_cst);
                    if (s.sleeping.load(std::memory_order_seq_cst) != 0u) {
                        p2_mask |= (1u << w);
                    }
                    ++woken;
                }
            }
            while (p2_mask != 0u) {
                const uint32_t w = static_cast<uint32_t>(__builtin_ctz(p2_mask));
                p2_mask &= (p2_mask - 1u);
                __gx_sysv_notify_one_u32(&slots[w].wake_gen);
            }
            if (woken < wake_cnt) {
                if (spin_st.spins > 200000u) {
                    // Fallback safety: force-wake remaining slots so Main can never deadlock.
                    for (uint32_t w = 1u; w < limit && woken < wake_cnt; ++w) {
                        auto& s = slots[w];
                        const uint32_t wg = s.wake_gen.load(std::memory_order_acquire);
                        s.wake_gen.store(wg + 1u, std::memory_order_seq_cst);
                        __gx_sysv_notify_one_u32(&s.wake_gen);
                        ++woken;
                    }
                    break;
                }
                spin_st.Step(1u);
            }
        }
        spin_st.Finish(1u, wake_cnt - woken);
    }

    void Wait(void* pool, uint32_t worker_id, void* wake_sem) noexcept {
        if (pool_ptr.load(std::memory_order_acquire) != pool || worker_id == 0 || worker_id >= MaxWorkers) {
            auto* w_vtbl = *reinterpret_cast<FnVoidPtrU32**>(wake_sem);
            w_vtbl[3](wake_sem, 0xFFFFFFFFu);
            return;
        }
        auto& s = slots[worker_id];
        const uint32_t my_gen = s.local_gen;
        // Fast path: CCD-0 workers (1..5) spin ~45 us (3072 pauses) to bridge all 7 intra-frame
        // parallel dispatches with ~15 ns wakeup latency; CCD-1 extra workers (6..15, `0x294a400`
        // only) spin ~15 us (1024 pauses) so they yield shared CCD-1 cores back to `bb:Resolve0`
        // immediately after `0x294a400` finishes. On <= 6 hardware-thread CPUs (e.g. 6c/6t i5-8400),
        // park after ~1 us (64 pauses) so 5 GX workers never burn ~1.8 ms/frame of idle spin on
        // cores shared with `bb:GpuComm`, `bb:DrawRec`, and `main`.
        const uint32_t hw_cpus = CachedHostCpuThreads();
        const int max_spins = (hw_cpus <= 8u) ? 64 : ((worker_id >= 6u) ? 1024 : 3072);
        for (int sp = 0; sp < max_spins; ++sp) {
            const uint32_t cur_gen = s.wake_gen.load(std::memory_order_acquire);
            if (cur_gen != my_gen) {
                s.local_gen = cur_gen;
                return;
            }
            _mm_pause();
        }
        // Slow path: park on per-worker futex / WaitOnAddress (0% CPU when idle or capped).
        s.sleeping.store(1u, std::memory_order_seq_cst);
        uint32_t cur_gen = s.wake_gen.load(std::memory_order_seq_cst);
        while (cur_gen == my_gen) {
            __gx_sysv_wait_u32(&s.wake_gen, my_gen);
            cur_gen = s.wake_gen.load(std::memory_order_acquire);
        }
        s.sleeping.store(0u, std::memory_order_relaxed);
        s.local_gen = cur_gen;
    }
};

GxPoolFastWake g_gx_fast_wake{};

inline bool IsTask294a400(const void* task) noexcept {
    if (task == nullptr) {
        return false;
    }
    const auto* t = static_cast<const uint8_t*>(task);
    if (*reinterpret_cast<const uint64_t*>(t + 0x00) != GX_VMA(0x535fbf0ULL)) {
        return false;
    }
    void* cb = *reinterpret_cast<void* const*>(t + 0x08);
    if (cb == nullptr) {
        return false;
    }
    auto* cb_vtbl = *reinterpret_cast<void* const* const*>(cb);
    return cb_vtbl != nullptr && cb_vtbl[2] == reinterpret_cast<void*>(GX_VMA(0x294a400ULL));
}

inline bool IsTask23054f0(const void* task) noexcept {
    if (task == nullptr) {
        return false;
    }
    const auto* t = static_cast<const uint8_t*>(task);
    if (*reinterpret_cast<const uint64_t*>(t + 0x00) != GX_VMA(0x535fbf0ULL)) {
        return false;
    }
    void* cb = *reinterpret_cast<void* const*>(t + 0x08);
    if (cb == nullptr) {
        return false;
    }
    auto* cb_vtbl = *reinterpret_cast<void* const* const*>(cb);
    return cb_vtbl != nullptr && cb_vtbl[2] == reinterpret_cast<void*>(GX_VMA(0x23054f0ULL));
}

// Track #2 Step 2 + Step 3: Native C++20 sidecar work-stealing deque pool replacing PS4's
// double-virtual-mutex `0xe47ab0`/`0xe47b60`/`0xe47d20` on the hot `GXWorkerTaskPool` path.
// Legacy `worker + 0x18` deques remain untouched and continue to be drained by workers 0..5
// so any external `eboot.bin` direct pusher stays 100% compatible.
struct GxFastDequePool {
    static constexpr uint32_t kMaxWorkers = 16u;
    static constexpr uint32_t kCap = 512u;
    static constexpr uint32_t kMask = kCap - 1u;

    struct alignas(64) Deque {
        std::atomic<uint8_t> lock{0u};
        std::atomic<uint32_t> count{0u};
        uint32_t head = 0u;
        uint32_t tail = 0u;
        void* items[kCap]{};

        void Acquire() noexcept {
            GxSpinState spin_st{};
            while (lock.exchange(1u, std::memory_order_acquire) != 0u) {
                while (lock.load(std::memory_order_relaxed) != 0u) {
                    spin_st.Step(0u);
                }
            }
        }
        void Release() noexcept {
            lock.store(0u, std::memory_order_release);
        }
        void Reset() noexcept {
            Acquire();
            head = 0u;
            tail = 0u;
            count.store(0u, std::memory_order_release);
            Release();
        }
        bool TryPush(void* task) noexcept {
            if (task == nullptr) {
                return true;
            }
            Acquire();
            const uint32_t n = tail - head;
            if (n >= kCap) {
                Release();
                return false;
            }
            items[tail & kMask] = task;
            ++tail;
            count.store(n + 1u, std::memory_order_release);
            Release();
            return true;
        }
        bool TryPop(void** out_task, bool only_294a400) noexcept {
            if (count.load(std::memory_order_acquire) == 0u) {
                return false;
            }
            Acquire();
            const uint32_t n = tail - head;
            if (n == 0u) {
                Release();
                return false;
            }
            void* front = items[head & kMask];
            if (only_294a400 && !IsTask294a400(front)) {
                Release();
                return false;
            }
            auto* f_vtbl = *reinterpret_cast<FnBoolPtrPtr**>(front);
            if (f_vtbl != nullptr && f_vtbl[1](front, out_task)) {
                Release();
                return true;
            }
            *out_task = front;
            ++head;
            count.store(n - 1u, std::memory_order_release);
            Release();
            return true;
        }
        // Deadlock-free single-lock steal: never holds two deque locks at once.
        // Returns one task directly in `*out_first` for immediate execution and
        // transfers any extra stolen tasks to `thief` after releasing `this`.
        bool TryStealTo(Deque& thief, void** out_first, bool only_294a400) noexcept {
            if (count.load(std::memory_order_acquire) == 0u) {
                return false;
            }
            Acquire();
            uint32_t n = tail - head;
            if (n == 0u) {
                Release();
                return false;
            }
            void* front = items[head & kMask];
            if (only_294a400 && !IsTask294a400(front)) {
                Release();
                return false;
            }
            auto* f_vtbl = *reinterpret_cast<FnBoolPtrPtr**>(front);
            void* split_task = nullptr;
            if (f_vtbl != nullptr && f_vtbl[2](front, &split_task) && split_task != nullptr) {
                Release();
                *out_first = split_task;
                return true;
            }
            *out_first = front;
            ++head;
            --n;
            void* extra_buf[16];
            uint32_t extra_n = 0u;
            uint32_t want_extra = n >> 1;
            if (want_extra > 16u) {
                want_extra = 16u;
            }
            while (extra_n < want_extra) {
                void* cand = items[head & kMask];
                if (only_294a400 && !IsTask294a400(cand)) {
                    break;
                }
                extra_buf[extra_n++] = cand;
                ++head;
                --n;
            }
            count.store(n, std::memory_order_release);
            Release();
            if (extra_n != 0u) {
                thief.Acquire();
                uint32_t tn = thief.tail - thief.head;
                uint32_t pushed = 0u;
                while (pushed < extra_n && tn < kCap) {
                    thief.items[thief.tail & kMask] = extra_buf[pushed++];
                    ++thief.tail;
                    ++tn;
                }
                thief.count.store(tn, std::memory_order_release);
                thief.Release();
                if (pushed < extra_n) {
                    // Extremely rare overflow: push remaining back to victim.
                    Acquire();
                    uint32_t vn = tail - head;
                    while (pushed < extra_n && vn < kCap) {
                        items[tail & kMask] = extra_buf[pushed++];
                        ++tail;
                        ++vn;
                    }
                    count.store(vn, std::memory_order_release);
                    Release();
                }
            }
            return true;
        }
    };

    alignas(64) std::atomic<void*> pool_ptr{nullptr};
    std::atomic<uint32_t> worker_count{0u};
    Deque deques[kMaxWorkers]{};

    void Init(void* pool, uint32_t count) noexcept {
        const uint32_t n = (count < kMaxWorkers) ? count : kMaxWorkers;
        for (uint32_t i = 0; i < kMaxWorkers; ++i) {
            deques[i].Reset();
        }
        worker_count.store(n, std::memory_order_relaxed);
        pool_ptr.store(pool, std::memory_order_release);
    }

    void Shutdown(void* pool) noexcept {
        void* expected = pool;
        pool_ptr.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }

    bool Active(void* pool) const noexcept {
        return gx_adhoc_opt::DequeFastEnabled() &&
               pool_ptr.load(std::memory_order_acquire) == pool;
    }

    bool Push(void* pool, uint32_t worker_id, void* task) noexcept {
        if (!Active(pool) || worker_id >= kMaxWorkers) {
            return false;
        }
        if (deques[worker_id].TryPush(task)) {
            gx_adhoc_opt::AddDequeFastOps(1ULL);
            return true;
        }
        return false;
    }

    bool Pop(void* pool, uint32_t worker_id, void** out_task, bool only_294a400) noexcept {
        if (worker_id >= kMaxWorkers || pool_ptr.load(std::memory_order_acquire) != pool) {
            return false;
        }
        if (deques[worker_id].TryPop(out_task, only_294a400)) {
            gx_adhoc_opt::AddDequeFastOps(1ULL);
            return true;
        }
        return false;
    }

    bool Steal(void* pool, uint32_t victim_id, uint32_t thief_id, void** out_first,
               bool only_294a400) noexcept {
        if (victim_id >= kMaxWorkers || thief_id >= kMaxWorkers ||
            pool_ptr.load(std::memory_order_acquire) != pool) {
            return false;
        }
        if (deques[victim_id].TryStealTo(deques[thief_id], out_first, only_294a400)) {
            gx_adhoc_opt::AddDequeFastOps(1ULL);
            return true;
        }
        return false;
    }

    uint32_t Count(void* pool, uint32_t worker_id) const noexcept {
        if (worker_id >= kMaxWorkers || pool_ptr.load(std::memory_order_acquire) != pool) {
            return 0u;
        }
        return deques[worker_id].count.load(std::memory_order_acquire);
    }

    void* PeekFront(void* pool, uint32_t worker_id) noexcept {
        if (worker_id >= kMaxWorkers || pool_ptr.load(std::memory_order_acquire) != pool) {
            return nullptr;
        }
        auto& dq = deques[worker_id];
        if (dq.count.load(std::memory_order_acquire) == 0u) {
            return nullptr;
        }
        dq.Acquire();
        void* res = (dq.tail != dq.head) ? dq.items[dq.head & kMask] : nullptr;
        dq.Release();
        return res;
    }

    uint32_t FindFullestVictim(void* pool, uint32_t self_id, uint32_t scan_limit,
                               uint32_t min_count) const noexcept {
        if (pool_ptr.load(std::memory_order_acquire) != pool) {
            return kMaxWorkers;
        }
        const uint32_t n = (scan_limit < kMaxWorkers) ? scan_limit : kMaxWorkers;
        uint32_t best_idx = kMaxWorkers;
        uint32_t best_cnt = min_count;
        for (uint32_t i = 0u; i < n; ++i) {
            if (i == self_id) {
                continue;
            }
            const uint32_t c = deques[i].count.load(std::memory_order_relaxed);
            if (c >= best_cnt) {
                best_cnt = c;
                best_idx = i;
            }
        }
        return best_idx;
    }

    bool HasAny(void* pool, uint32_t wc) const noexcept {
        if (pool_ptr.load(std::memory_order_acquire) != pool) {
            return false;
        }
        const uint32_t n = (wc < kMaxWorkers) ? wc : kMaxWorkers;
        for (uint32_t i = 0; i < n; ++i) {
            if (deques[i].count.load(std::memory_order_acquire) != 0u) {
                return true;
            }
        }
        return false;
    }
};

GxFastDequePool g_gx_fast_deques{};
// Set to 1 ONLY when the current idle-to-active batch contains verified `0x294a400` tasks,
// unlocking extra PC workers (worker_id >= 6). Always cleared when the pool returns to idle.
std::atomic<uint8_t> g_gx_batch_allow_extra{0u};
// Monotonic flush epoch incremented on every WakeWorkers/Flush so per-flush read-only caches
// (such as `0x225bdd0`'s flattened RB-tree node table) are automatically invalidated with zero cost.
std::atomic<uint64_t> g_gx_pool_flush_epoch{1ULL};
// Last worker ID that transitioned to idle inside `GXWorkerThreadContext_ThreadMainLoop`
// (zero-cost relaxed store for `GxPoolXRay` CCD-0 vs CCD-1 straggler attribution).
std::atomic<uint32_t> g_gx_last_idle_worker{0u};
// Adaptive CCD-1 extra-worker gate for `0x294a400` (`MOMainThread`-only):
// Live A/B proved lightweight scenes (Hunter's Dream `128..157` items) regress +0.08..+0.14 ms
// and 2.7x jitter when waking 6 sleeping CCD-1 workers across Infinity Fabric, whereas heavy
// outdoor scenes (Central Yharnam `417..493` items) gain -0.42 ms. Hysteresis `200 / 240` items
// keeps light/interior scenes 100% on local-L3 CCD-0 (`w=6`) and automatically engages `w=12`
// for heavy scenes.
uint32_t g_gx_294_batch_items = 0u;
uint32_t g_gx_294_prev_items = 0u;
bool g_gx_294_use_extra = false;

struct GxRbTreeFlatCache {
    static constexpr uint32_t kMaxNodes = 2048u;
    std::atomic<uint8_t> build_lock{0u};
    alignas(64) std::atomic<uint64_t> ready_epoch{0ULL};
    void* ready_tree = nullptr;
    void* ready_first = nullptr;
    uint32_t count = 0u;
    void* nodes[kMaxNodes]{};

    static inline uint8_t* RbNext(uint8_t* cur) noexcept {
        if (cur[0x19] != 0u) {
            return cur;
        }
        uint8_t* right = *reinterpret_cast<uint8_t**>(cur + 0x10);
        if (right[0x19] == 0u) {
            cur = right;
            for (;;) {
                uint8_t* left = *reinterpret_cast<uint8_t**>(cur + 0x00);
                if (left[0x19] != 0u) {
                    break;
                }
                cur = left;
            }
            return cur;
        }
        for (;;) {
            uint8_t* parent = *reinterpret_cast<uint8_t**>(cur + 0x08);
            if (parent[0x19] != 0u) {
                return parent;
            }
            if (cur == *reinterpret_cast<uint8_t**>(parent + 0x10)) {
                cur = parent;
            } else {
                return parent;
            }
        }
    }

    // Returns pointer to flattened node array if cached for `(epoch, tree_root, first_node)`,
    // building it once per epoch if needed. Returns `nullptr` if a second distinct tree is seen
    // in the same epoch (caller falls back to O(N) chunk-local linear walk without racing).
    void* const* AcquireForEpoch(uint64_t epoch, void* tree_root, uint32_t& out_count) noexcept {
        if (tree_root == nullptr) {
            out_count = 0u;
            return nullptr;
        }
        void* first_node = *reinterpret_cast<void**>(tree_root);
        if (ready_epoch.load(std::memory_order_acquire) == epoch) {
            if (ready_tree == tree_root && ready_first == first_node) {
                out_count = count;
                return nodes;
            }
            out_count = 0u;
            return nullptr;
        }
        GxSpinState lock_spin{};
        while (build_lock.exchange(1u, std::memory_order_acquire) != 0u) {
            while (build_lock.load(std::memory_order_relaxed) != 0u) {
                lock_spin.Step(0u);
            }
        }
        if (ready_epoch.load(std::memory_order_relaxed) == epoch) {
            const bool match = (ready_tree == tree_root && ready_first == first_node);
            const uint32_t n = match ? count : 0u;
            build_lock.store(0u, std::memory_order_release);
            out_count = n;
            return match ? nodes : nullptr;
        }
        uint32_t n = 0u;
        auto* cur = static_cast<uint8_t*>(first_node);
        auto* head = static_cast<uint8_t*>(tree_root);
        while (cur != head && cur != nullptr && n < kMaxNodes) {
            nodes[n++] = cur;
            cur = RbNext(cur);
        }
        ready_tree = tree_root;
        ready_first = first_node;
        count = n;
        ready_epoch.store(epoch, std::memory_order_release);
        build_lock.store(0u, std::memory_order_release);
        out_count = n;
        return nodes;
    }
};

GxRbTreeFlatCache g_gx_rbtree_flat_cache{};

// Dual-ring 64-bit hash combining two independent SSE4.2 hardware CRC32C lanes (GF(2)) with a
// non-linear 64-bit multiplicative accumulator (Z / 2^64) + SplitMix64 finalizer.
// Zero lookup tables and ~25x faster than PS4's byte-by-byte CRC64 loop (`0xe48060`).
// Note: NEVER finalize two 32-bit CRC32C lanes via `_mm_crc32_u64(h0, h1)` / `_mm_crc32_u64(h1, h0)`:
// because `crc32(a, b)` XORs 32-bit `a` into the low 32 bits of `b`, both calls reduce to
// `crc32(0, h0 ^ h1)`, making `lo == hi` and deterministically cancelling any uniform 16-byte
// `vec4(v, v, v, v)` difference (e.g. `p30` instanced lighting/fade params) to zero!
// Downstream `0x225d410` never reads the temporary grouping hashes at `entry+0x40..0x58`.
[[gnu::always_inline]] inline uint64_t FastHash64Crc(const void* data, size_t bytes) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t c0 = 0x517cc1b7ULL;
    uint64_t c1 = 0x9e3779b9ULL;
    uint64_t m = static_cast<uint64_t>(bytes) * 0x9e3779b97f4a7c15ULL;
    size_t off = 0u;
    for (; off + 16u <= bytes; off += 16u) {
        uint64_t q0 = 0ULL;
        uint64_t q1 = 0ULL;
        std::memcpy(&q0, p + off, 8u);
        std::memcpy(&q1, p + off + 8u, 8u);
        c0 = _mm_crc32_u64(c0, q0);
        c1 = _mm_crc32_u64(c1, q1);
        m = (m ^ q0) * 0xbf58476d1ce4e5b9ULL;
        m ^= m >> 31;
        m = (m ^ q1) * 0x94d049bb133111ebULL;
        m ^= m >> 29;
    }
    if (off + 8u <= bytes) {
        uint64_t q = 0ULL;
        std::memcpy(&q, p + off, 8u);
        c0 = _mm_crc32_u64(c0, q);
        m = (m ^ q) * 0xbf58476d1ce4e5b9ULL;
        m ^= m >> 31;
        off += 8u;
    }
    while (off < bytes) {
        c1 = _mm_crc32_u8(static_cast<uint32_t>(c1), p[off]);
        m = (m ^ static_cast<uint64_t>(p[off])) * 0x94d049bb133111ebULL;
        ++off;
    }
    const uint64_t crc64 =
        ((c1 & 0xFFFFFFFFULL) << 32) | (c0 & 0xFFFFFFFFULL);
    uint64_t h = m ^ crc64;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return h;
}

struct InstBatchSortRec {
    uint64_t k0;
    uint64_t h40;
    uint64_t h48;
    uint64_t h50;
    uint64_t h58;
    uint8_t* entry;
    uint32_t orig_idx;
};

[[gnu::always_inline]] inline bool InstBatchKeyLess(const InstBatchSortRec& a,
                                                    const InstBatchSortRec& b) noexcept {
    if (a.k0 != b.k0) return a.k0 < b.k0;
    if (a.h40 != b.h40) return a.h40 < b.h40;
    if (a.h48 != b.h48) return a.h48 < b.h48;
    if (a.h50 != b.h50) return a.h50 < b.h50;
    if (a.h58 != b.h58) return a.h58 < b.h58;
    // Preserve exact PS4 `std::map` insertion order so `first_entry` matches 100% with zero heap alloc.
    return a.orig_idx < b.orig_idx;
}

[[gnu::always_inline]] inline bool InstBatchKeyEqual(const InstBatchSortRec& a,
                                                     const InstBatchSortRec& b) noexcept {
    return a.k0 == b.k0 && a.h40 == b.h40 && a.h48 == b.h48 && a.h50 == b.h50 && a.h58 == b.h58;
}

// Native C++20 replacement for `0x225a750` (3,143 B) eliminating per-frame heap-allocated `std::map`
// RB-tree (`0x225e310`), per-group heap `std::vector`s (`0x225c860`), heap compatibility checks,
// recursive RB-tree frees (`0x225d100`), and byte-at-a-time CRC64 (`0xe48060`) on instanced props.
inline bool ExecuteInstancedBucketFast(void* rb_node, uint8_t* rbx,
                                       uint32_t subPassMin = 0u,
                                       uint32_t subPassMax = 0x3fu) noexcept {
    using FnPushCb = void (GX_SYSV_ABI *)(void*, void*, void*, uint32_t);
    using FnAllocPkt = void* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t, uint32_t);
    using FnAllocStaging = uint8_t* (GX_SYSV_ABI *)(void*, uint32_t, uint32_t);

    auto* fn_228e7a0 = reinterpret_cast<FnPushCb>(GX_VMA(0x228e7a0ULL));
    auto* fn_2289bb0 = reinterpret_cast<FnAllocPkt>(GX_VMA(0x2289bb0ULL));
    auto* fn_e45560 = reinterpret_cast<FnAllocStaging>(GX_VMA(0xe45560ULL));

    auto* bucket = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(rb_node) + 0x30);
    auto** vec_begin = *reinterpret_cast<uint8_t***>(bucket + 0x08);
    auto** vec_end = *reinterpret_cast<uint8_t***>(bucket + 0x10);
    if (vec_end <= vec_begin) {
        return true;
    }
    const size_t count = static_cast<size_t>(vec_end - vec_begin);
    const auto remapGroupId = [subPassMin, subPassMax](int32_t gid) noexcept -> int32_t {
        if (subPassMin == 0u && subPassMax >= 0x3fu) {
            return gid;
        }
        const uint32_t g = static_cast<uint32_t>(gid) & 0x3fu;
        const uint32_t span = subPassMax - subPassMin;
        const uint32_t mapped = subPassMin + ((g <= span) ? g : span);
        return static_cast<int32_t>(mapped);
    };

    // Exact count == 1 fast path (mirrors 0x225a7ee..0x225a86e)
    if (count == 1u) {
        uint8_t* entry = vec_begin[0];
        const int32_t group_id = remapGroupId(
            static_cast<int32_t>(*reinterpret_cast<const int16_t*>(entry + 0x18)));
        uint8_t* inst_ptr = *reinterpret_cast<uint8_t**>(entry + 0x68);
        const uint32_t sort_key = *reinterpret_cast<const uint32_t*>(inst_ptr + 0x50);
        rbx[0x400] = 1u;
        rbx[0x401] = 1u;
        rbx[0x402] = 0u;
        rbx[0x403] = 0u;
        *reinterpret_cast<int32_t*>(rbx + 0x118) = group_id;
        *reinterpret_cast<uint32_t*>(rbx + 0x11c) = sort_key;
        fn_228e7a0(rbx, reinterpret_cast<void*>(GX_VMA(0x225c7a0ULL)), entry, 0u);
        rbx[0x400] = 0u;
        rbx[0x403] = 0u;
        rbx[0x402] = 0u;
        if (rbx[0x401] == 0u) {
            fn_2289bb0(*reinterpret_cast<void**>(rbx + 0x450), 0xffu, 0u, 4u);
        }
        *reinterpret_cast<int32_t*>(rbx + 0x118) = 0;
        *reinterpret_cast<uint32_t*>(rbx + 0x11c) = 0u;
        return true;
    }

    // Safety fallback for extreme (>256 same-bucket) counts -> stock 0x225a750
    static constexpr size_t kMaxStackInst = 256u;
    if (count > kMaxStackInst) {
        void* fake_root = rb_node;
        reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*, int32_t)>(GX_VMA(0x225a750ULL))(
            &fake_root, rbx, 0);
        return (subPassMin == 0u && subPassMax >= 0x3fu);
    }

    InstBatchSortRec recs[kMaxStackInst];
    const void* prev_p28 = nullptr;
    const void* prev_p30 = nullptr;
    const void* prev_p38 = nullptr;
    uint64_t prev_h48 = 0ULL;
    uint64_t prev_h50 = 0ULL;
    uint64_t prev_h58 = 0ULL;
    bool all_same = true;

    for (size_t i = 0u; i < count; ++i) {
        uint8_t* entry = vec_begin[i];
        const uint64_t h40 = FastHash64Crc(entry, 0x20u);
        *reinterpret_cast<uint64_t*>(entry + 0x40) = h40;

        uint64_t h48 = *reinterpret_cast<const uint64_t*>(entry + 0x48);
        if (const void* p28 = *reinterpret_cast<void* const*>(entry + 0x28)) {
            if (p28 == prev_p28) {
                h48 = prev_h48;
            } else {
                h48 = FastHash64Crc(p28, 0xb0u);
                prev_p28 = p28;
                prev_h48 = h48;
            }
            *reinterpret_cast<uint64_t*>(entry + 0x48) = h48;
        }

        uint64_t h50 = *reinterpret_cast<const uint64_t*>(entry + 0x50);
        if (const void* p30 = *reinterpret_cast<void* const*>(entry + 0x30)) {
            if (p30 == prev_p30) {
                h50 = prev_h50;
            } else {
                h50 = FastHash64Crc(p30, 0x30u);
                prev_p30 = p30;
                prev_h50 = h50;
            }
            *reinterpret_cast<uint64_t*>(entry + 0x50) = h50;
        }

        uint64_t h58 = *reinterpret_cast<const uint64_t*>(entry + 0x58);
        if (const void* p38 = *reinterpret_cast<void* const*>(entry + 0x38)) {
            if (p38 == prev_p38) {
                h58 = prev_h58;
            } else {
                h58 = FastHash64Crc(p38, 0x80u);
                prev_p38 = p38;
                prev_h58 = h58;
            }
            *reinterpret_cast<uint64_t*>(entry + 0x58) = h58;
        }

        recs[i] = {
            *reinterpret_cast<const uint64_t*>(entry),
            h40,
            h48,
            h50,
            h58,
            entry,
            static_cast<uint32_t>(i),
        };
        if (i != 0u && all_same && !InstBatchKeyEqual(recs[0], recs[i])) {
            all_same = false;
        }
    }

    if (!all_same) {
        std::sort(recs, recs + count, InstBatchKeyLess);
    }

    const int32_t mode_513acc8 = *reinterpret_cast<const int32_t*>(GX_VMA(0x513acc8ULL));
    const uint32_t dist_cfg = *reinterpret_cast<const uint32_t*>(GX_VMA(0x513acccULL));
    const uint8_t flag_56c3e68 = (*reinterpret_cast<const uint8_t*>(GX_VMA(0x56c3e68ULL)) != 0u) ? 1u : 0u;
    void* const cb_225d020 = reinterpret_cast<void*>(GX_VMA(0x225d020ULL));

    size_t g_start = 0u;
    while (g_start < count) {
        size_t g_end = g_start + 1u;
        if (all_same) {
            g_end = count;
        } else {
            while (g_end < count && InstBatchKeyEqual(recs[g_start], recs[g_end])) {
                ++g_end;
            }
        }

        const size_t g_cnt = g_end - g_start;
        uint8_t* first_entry = recs[g_start].entry;
        const uint32_t alloc_sz = static_cast<uint32_t>(g_cnt * 8u + 0x68u);
        uint8_t* out_pkt =
            fn_e45560(*reinterpret_cast<uint8_t**>(rbx + 0x450) + 0x38, alloc_sz, 0x10u);

        std::memcpy(out_pkt, first_entry, 0x60u);
        *reinterpret_cast<uint32_t*>(out_pkt + 0x60) = static_cast<uint32_t>(g_cnt);
        auto** out_insts = reinterpret_cast<uint8_t**>(out_pkt + 0x68);
        for (size_t k = 0u; k < g_cnt; ++k) {
            out_insts[k] = *reinterpret_cast<uint8_t**>(recs[g_start + k].entry + 0x68);
        }

        // Exact ascending signed-int32 sort on `*(int32_t*)(inst + 0x50)` (mirrors 0x225c940)
        if (g_cnt <= 16u) {
            for (size_t i = 1u; i < g_cnt; ++i) {
                uint8_t* cur = out_insts[i];
                const int32_t cur_k = *reinterpret_cast<const int32_t*>(cur + 0x50);
                size_t j = i;
                while (j > 0u &&
                       cur_k < *reinterpret_cast<const int32_t*>(out_insts[j - 1u] + 0x50)) {
                    out_insts[j] = out_insts[j - 1u];
                    --j;
                }
                out_insts[j] = cur;
            }
        } else {
            std::sort(out_insts, out_insts + g_cnt, [](const uint8_t* a, const uint8_t* b) noexcept {
                return *reinterpret_cast<const int32_t*>(a + 0x50) <
                       *reinterpret_cast<const int32_t*>(b + 0x50);
            });
        }

        uint32_t dist_mode = 0u;
        uint8_t r8_flag = 0u;
        if (mode_513acc8 == 2) {
            if (out_pkt[0x1b] == 4u) {
                dist_mode = dist_cfg;
                r8_flag = flag_56c3e68;
            }
        } else if (mode_513acc8 == 1) {
            const uint8_t* p0 = *reinterpret_cast<const uint8_t* const*>(out_pkt);
            if ((p0[0x248] & 4u) != 0u) {
                dist_mode = dist_cfg;
                r8_flag = flag_56c3e68;
            }
        }

        uint32_t sort_key = 0x7fffffffu;
        if (dist_mode == 0u) {
            // Since out_insts is already sorted ascending by *(int32_t*)(inst + 0x50), min is out_insts[0]!
            const int32_t first_k = *reinterpret_cast<const int32_t*>(out_insts[0] + 0x50);
            sort_key = static_cast<uint32_t>((first_k < 0x7fffffff) ? first_k : 0x7fffffff);
        } else if (dist_mode == 1u) {
            uint32_t sum = 0u;
            for (size_t k = 0u; k < g_cnt; ++k) {
                sum += *reinterpret_cast<const uint32_t*>(out_insts[k] + 0x50);
            }
            sort_key = sum / static_cast<uint32_t>(g_cnt);
        } else if (dist_mode == 2u) {
            // Sorted ascending -> max is out_insts[g_cnt - 1], clamped >= 0 (matches initial esi=0)
            const int32_t last_k = *reinterpret_cast<const int32_t*>(out_insts[g_cnt - 1u] + 0x50);
            sort_key = static_cast<uint32_t>((last_k > 0) ? last_k : 0);
        }

        int32_t group_id = static_cast<int32_t>(*reinterpret_cast<const int16_t*>(out_pkt + 0x18));
        if (group_id == 4 && r8_flag != 0u) {
            group_id += 1;
        }
        group_id = remapGroupId(group_id);
        rbx[0x400] = 1u;
        rbx[0x401] = 1u;
        rbx[0x402] = 0u;
        rbx[0x403] = 0u;
        *reinterpret_cast<int32_t*>(rbx + 0x118) = group_id;
        *reinterpret_cast<uint32_t*>(rbx + 0x11c) = sort_key;
        fn_228e7a0(rbx, cb_225d020, out_pkt, 0u);
        rbx[0x400] = 0u;
        rbx[0x403] = 0u;
        rbx[0x402] = 0u;
        if (rbx[0x401] == 0u) {
            fn_2289bb0(*reinterpret_cast<void**>(rbx + 0x450), 0xffu, 0u, 4u);
        }
        *reinterpret_cast<int32_t*>(rbx + 0x118) = 0;
        *reinterpret_cast<uint32_t*>(rbx + 0x11c) = 0u;

        g_start = g_end;
    }
    return true;
}

extern "C" __attribute__((visibility("hidden"))) bool bb_gx_flush_instancing_sync(
    void* pInstMgr, uint8_t* passCtx, uint32_t subPassMin, uint32_t subPassMax) noexcept {
    if (pInstMgr == nullptr || passCtx == nullptr) {
        return true;
    }
    auto* mgrBytes = static_cast<uint8_t*>(pInstMgr);
    const uint64_t treeSize = *reinterpret_cast<const uint64_t*>(mgrBytes + 0x18);
    if (treeSize == 0ULL) {
        return true;
    }
    auto* head = *reinterpret_cast<uint8_t**>(mgrBytes + 0x10);
    if (head == nullptr) {
        return true;
    }
    bool allRemapped = true;
    auto* cur = *reinterpret_cast<uint8_t**>(head); // leftmost node
    uint64_t guard = 0ULL;
    while (cur != head && cur != nullptr && cur[0x19] == 0u && guard < treeSize + 16ULL) {
        if (!ExecuteInstancedBucketFast(cur, passCtx, subPassMin, subPassMax)) {
            allRemapped = false;
        }
        cur = GxRbTreeFlatCache::RbNext(cur);
        ++guard;
    }
    return allRemapped;
}

// Track #2 Step 4A + Batch 2: Native C++20 replacement for `0x225bdd0` + `0x225a750`,
// eliminating FromSoftware's O(N^2) RB-tree seek, byte-by-byte CRC64, and per-frame heap RB-trees.
inline void ExecuteParTask225bdd0Linear(void* cb, const int32_t* range, uint32_t worker_id) noexcept {
    auto* r15 = static_cast<uint8_t*>(cb);
    const int32_t start = range[0];
    const int32_t end = range[1];
    if (start >= end) {
        return;
    }

    alignas(16) uint8_t local_ctx[0x4b0];
    std::memset(local_ctx, 0, sizeof(local_ctx));

    void* r12 = *reinterpret_cast<void**>(r15 + static_cast<size_t>(worker_id) * 8ULL + 0x18ULL);
    const uint32_t field10 = *reinterpret_cast<const uint32_t*>(r15 + 0x10);
    const uint32_t field14 = *reinterpret_cast<const uint32_t*>(r15 + 0x14);

    *reinterpret_cast<uint64_t*>(local_ctx + 0x000) = GX_VMA(0x53b7fe0ULL);
    const void* kIdent4x4 = reinterpret_cast<const void*>(GX_VMA(0x5128a40ULL));
    std::memcpy(local_ctx + 0x010, kIdent4x4, 0x40);
    std::memcpy(local_ctx + 0x050, kIdent4x4, 0x40);
    std::memcpy(local_ctx + 0x090, kIdent4x4, 0x40);
    std::memcpy(local_ctx + 0x0d0, kIdent4x4, 0x40);

    reinterpret_cast<FnVoidPtr>(GX_VMA(0x22919c0ULL))(local_ctx + 0x120);
    *reinterpret_cast<void**>(local_ctx + 0x3f0) = local_ctx + 0x120;
    *reinterpret_cast<uint64_t*>(local_ctx + 0x000) = GX_VMA(0x53b7f90ULL);
    *reinterpret_cast<void**>(local_ctx + 0x450) = r12;
    *reinterpret_cast<uint32_t*>(local_ctx + 0x458) = 1u;
    *reinterpret_cast<uint32_t*>(local_ctx + 0x45c) = 1u;
    *reinterpret_cast<void**>(local_ctx + 0x4a0) =
        reinterpret_cast<FnPtrVoid>(GX_VMA(0x2bbfe78ULL))();
    *reinterpret_cast<uint32_t*>(local_ctx + 0x110) = field10;
    *reinterpret_cast<uint32_t*>(local_ctx + 0x114) = field14;

    auto* fn_225a750 = reinterpret_cast<void (GX_SYSV_ABI *)(void*, void*, int32_t)>(GX_VMA(0x225a750ULL));
    auto* owner = *reinterpret_cast<uint8_t**>(r15 + 0x08);
    void* tree_root = *reinterpret_cast<void**>(owner + 0x10);

    const uint64_t epoch = g_gx_pool_flush_epoch.load(std::memory_order_relaxed);
    uint32_t flat_cnt = 0u;
    void* const* flat_nodes = g_gx_rbtree_flat_cache.AcquireForEpoch(epoch, tree_root, flat_cnt);

    uint64_t linear_hits = 0ULL;
    if (flat_nodes != nullptr) {
        for (int32_t idx = start; idx < end; ++idx) {
            if (idx >= 0 && static_cast<uint32_t>(idx) < flat_cnt) {
                ExecuteInstancedBucketFast(flat_nodes[idx], local_ctx);
                ++linear_hits;
            } else {
                fn_225a750(tree_root, local_ctx, idx);
            }
        }
    } else if (tree_root != nullptr) {
        // Fallback O(N) advancing iterator if a second distinct tree appears in the same epoch.
        auto* cur = *reinterpret_cast<uint8_t**>(tree_root);
        auto* head = static_cast<uint8_t*>(tree_root);
        int32_t pos = 0;
        while (pos < start && cur != head && cur != nullptr) {
            cur = GxRbTreeFlatCache::RbNext(cur);
            ++pos;
        }
        for (int32_t idx = start; idx < end; ++idx) {
            if (cur != head && cur != nullptr) {
                ExecuteInstancedBucketFast(cur, local_ctx);
                cur = GxRbTreeFlatCache::RbNext(cur);
                ++linear_hits;
            } else {
                fn_225a750(tree_root, local_ctx, idx);
            }
        }
    }
    if (linear_hits != 0ULL) {
        gx_adhoc_opt::AddRbTreeLinearIters(linear_hits);
    }
}

// Track #2 Step 4B: Native C++20 replacement for `0x294a400` (214 B).
// Passes the worker's own lock-free 384 KiB TLSF arena (`cur_worker + 0xc8`) into
// `factory->vtbl[0x80]` instead of `nullptr`, eliminating ~260/frame global mutex-locked
// system heap (`0x5540680`) alloc+free contentions across all 10 concurrent GXWorkers.
inline void ExecuteParTask294a400Tlsf(void* cb, const int32_t* range, uint32_t worker_id) noexcept {
    auto* cb_bytes = static_cast<uint8_t*>(cb);
    auto* gx_dev = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    auto** def_ctxs = *reinterpret_cast<void***>(gx_dev + 0x58);
    void* p_def_ctx = def_ctxs[worker_id];

    void* factory = *reinterpret_cast<void**>(cb_bytes + 0x08);
    auto* factory_vtbl = *reinterpret_cast<void* (***)(void*, void*, void*)>(factory);

    uint8_t* fs_base = gx_read_fs_base();
    auto* cur_worker = *reinterpret_cast<uint8_t**>(
        fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL)));
    uint8_t* worker_arena =
        (cur_worker != nullptr) ? *reinterpret_cast<uint8_t**>(cur_worker + 0xc0) : nullptr;
    void* worker_alloc =
        (worker_arena != nullptr && *reinterpret_cast<void**>(cur_worker + 0xd0) != nullptr)
            ? static_cast<void*>(cur_worker + 0xc8)
            : nullptr;

    auto* rbx = static_cast<uint8_t*>(factory_vtbl[0x80 / 8](factory, p_def_ctx, worker_alloc));
    if (rbx == nullptr && worker_alloc != nullptr) {
        rbx = static_cast<uint8_t*>(factory_vtbl[0x80 / 8](factory, p_def_ctx, nullptr));
    }
    if (rbx == nullptr) {
        return;
    }
    const bool in_worker_arena =
        (worker_arena != nullptr && rbx >= worker_arena && rbx < worker_arena + 0x60000ULL);
    if (in_worker_arena) {
        gx_adhoc_opt::AddTlsf294Hits(1ULL);
    }

    auto* draw_list = *reinterpret_cast<uint8_t**>(cb_bytes + 0x10);
    void* r12 = *reinterpret_cast<void**>(rbx + 0x430);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x219fb70ULL))(r12);
    reinterpret_cast<void (*)(void*, void*, int32_t, int32_t, uint32_t)>(GX_VMA(0xec7470ULL))(
        draw_list, rbx, range[0], range[1], 2u);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x219fcc0ULL))(r12);

    const uint32_t first_idx = static_cast<uint32_t>(range[0]);
    const auto* items_base = *reinterpret_cast<const uint8_t* const*>(draw_list + 0x08);
    const uint32_t sort_hi =
        *reinterpret_cast<const uint32_t*>(items_base + static_cast<size_t>(first_idx) * 24ULL) &
        0xFFFF0000u;
    const uint32_t sort_key = sort_hi | (first_idx & 0xFFFFu);
    reinterpret_cast<uint8_t (*)(void*, void*, uint32_t)>(GX_VMA(0x2194340ULL))(
        gx_dev, r12, sort_key);

    void* owner_heap = in_worker_arena
                           ? worker_alloc
                           : reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(rbx);
    auto* rbx_vtbl = *reinterpret_cast<FnVoidPtr**>(rbx);
    rbx_vtbl[0](rbx);
    auto* heap_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_heap);
    heap_vtbl[0x70 / 8](owner_heap, rbx);
}

inline uint32_t GetBasePrimaryWorkerCap(uint32_t total_w) noexcept {
    // On 5-8 hardware-thread CPUs (6c/6t i5-8400, 4c/8t Steam Deck, 8c/8t), DrawPipe runs
    // Stage A + Stage B + bb:VkRecorder alongside GX. Capping primary GX concurrency to 4
    // (Main + 3 GXWorkers; workers 4..5 stay parked at 0% CPU) leaves cores free for the GPU
    // pipeline, eliminating OS preemption tails without touching >=12-thread CPUs.
    const uint32_t s_cap = GetGxRuntimeFlags().gx_max_workers;
    return (total_w < s_cap) ? total_w : s_cap;
}

inline void ComputeWakePlan(
    uint8_t* pool_base,
    uint32_t requested_max_workers,
    bool active_now,
    uint32_t cur_idle,
    uint32_t& out_wake_cnt,
    uint32_t& out_max_worker_id) noexcept
{
    const uint32_t total_w = *reinterpret_cast<uint32_t*>(pool_base + 0x08);
    const uint32_t total_avail = (total_w > 0u) ? (total_w - 1u) : 0u;
    const uint32_t base_primary = GetBasePrimaryWorkerCap(total_w);
    const bool allow_extra =
        (total_w > 6u) &&
        (g_gx_batch_allow_extra.load(std::memory_order_acquire) != 0u) &&
        (requested_max_workers != 1u);

    const uint32_t max_w_id = allow_extra ? total_w : base_primary;
    const uint32_t parked_extra = (total_w > max_w_id) ? (total_w - max_w_id) : 0u;

    uint32_t eligible_avail = (max_w_id > 0u) ? (max_w_id - 1u) : 0u;
    if (active_now) {
        const uint32_t eligible_idle = (cur_idle > parked_extra) ? (cur_idle - parked_extra) : 0u;
        if (eligible_avail > eligible_idle) {
            eligible_avail = eligible_idle;
        }
    }

    uint32_t wake_cnt = eligible_avail;
    if (!allow_extra && requested_max_workers != 0u) {
        const uint32_t req = requested_max_workers - 1u;
        if (req < wake_cnt) {
            wake_cnt = req;
        }
    }
    if (wake_cnt > total_avail) {
        wake_cnt = total_avail;
    }

    // Task-count-aware wake sizing on idle-to-active flushes:
    // Never wake idle CCD-1 (or unneeded CCD-0) workers from futex when a flush has
    // 0 tasks, 1 unsplittable task, or fewer queued chunks than available workers.
    uint32_t final_max_w_id = max_w_id;
    if (!active_now && wake_cnt != 0u) {
        auto* wb = *reinterpret_cast<uint8_t**>(pool_base + 0x00);
        uint32_t total_queued = 0u;
        uint32_t max_nonempty_w = 0u;
        uint32_t legacy_w0 = 0u;
        for (uint32_t w = 0u; w < total_w; ++w) {
            const uint32_t fc = g_gx_fast_deques.Count(pool_base, w);
            const uint32_t lc =
                (wb != nullptr)
                    ? static_cast<uint32_t>(*reinterpret_cast<const volatile uint64_t*>(
                          wb + static_cast<size_t>(w) * 0x530ULL + 0x38ULL))
                    : 0u;
            if (w == 0u) {
                legacy_w0 = lc;
            }
            const uint32_t c = fc + lc;
            total_queued += c;
            if (c != 0u && w > max_nonempty_w) {
                max_nonempty_w = w;
            }
        }

        uint32_t needed = 0u;
        if (total_queued == 0u) {
            needed = 0u;
        } else if (total_queued == 1u && max_nonempty_w == 0u) {
            if (legacy_w0 != 0u) {
                needed = wake_cnt;
            } else {
                void* front = g_gx_fast_deques.PeekFront(pool_base, 0u);
                if (front != nullptr &&
                    *reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(front)) ==
                        GX_VMA(0x535fbf0ULL)) {
                    const auto* tf = static_cast<const uint8_t*>(front);
                    const int32_t span = *reinterpret_cast<const int32_t*>(tf + 0x14) -
                                         *reinterpret_cast<const int32_t*>(tf + 0x10);
                    int32_t grain = *reinterpret_cast<const int32_t*>(tf + 0x18);
                    if (grain <= 0) {
                        grain = 1;
                    }
                    if (span >= grain * 2) {
                        const int32_t chunks = span / grain;
                        needed = (chunks > 1) ? static_cast<uint32_t>(chunks - 1) : 0u;
                    }
                }
            }
        } else {
            needed = (total_queued > 1u) ? (total_queued - 1u) : 0u;
            if (max_nonempty_w > needed) {
                needed = max_nonempty_w;
            }
        }

        if (wake_cnt > needed) {
            wake_cnt = needed;
        }
        if (wake_cnt <= 5u && max_nonempty_w < 6u && final_max_w_id > 6u) {
            final_max_w_id = 6u;
        }
    }

    out_wake_cnt = wake_cnt;
    out_max_worker_id = final_max_w_id;
}

} // namespace

extern "C" {

// Forward declarations for internal calls within 04_SceneRenderer
void GXDeferredReleaseQueue_InitRingBuffer(void* self); // 0x21ba300
void GXWorkerThreadContext_ExecuteOneTaskOrSteal(void* self); // 0x21b9980
void GXWorkerThreadContext_InitializeMasterWorker(void* self, void* pool); // 0x21b9430
void GXWorkerThreadContext_InitializeAndSpawnWorker(
    void* self, void* pool, uint64_t stack_size, uint32_t worker_id, uint64_t affinity_mask); // 0x21b9110
void GXWorkerThreadContext_Dtor(void* self); // 0x21b8f50
void GXWorkStealingDeque_Dtor(void* self); // 0x21b8bc0
void GXWorkerTaskPool_WaitForIdleWorkers(void* self); // 0x21b89a0
void GXWorkerTaskPool_FlushAndExecuteAllTasks(void* self); // 0x21b8710
void GXWorkerTaskPool_WakeWorkers(void* self, void* queue, uint32_t max_workers); // 0x21b8670
void* GXInternalTaskPool_AllocateTaskNode(void* pool_slot); // 0x21b7f60
void GXInternalTaskPool_Dtor(void* self); // 0x21b6d20
void GXRenderThread_Dtor(void* self); // 0x21b6770
void GXRenderThread_Ctor(void* self, void* arg1, void* owner, void* init_params); // 0x21b6620

// ============================================================================
// [1] 0x21b9f40 (75 B) - GXDeferredReleaseQueue_CtorWithParent
// ============================================================================
void GXDeferredReleaseQueue_CtorWithParent(void* self, void* parent) {
    auto* base = static_cast<uint8_t*>(self);
    uint32_t flags = (*reinterpret_cast<uint32_t*>(base + 0x08) & 0x80000000u) | 0x40000000u;
    *reinterpret_cast<uint32_t*>(base + 0x08) = flags;
    *reinterpret_cast<uint64_t*>(base + 0x00) = GX_VMA(0x53b6c80ULL);
    *reinterpret_cast<uint16_t*>(base + 0x20) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x18) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x10) = reinterpret_cast<uint64_t>(parent);
    if (parent != nullptr) {
        auto* pbase = static_cast<uint8_t*>(parent);
        auto* ref_ptr = reinterpret_cast<uint32_t*>(pbase + 0x08);
        uint32_t ref_cnt = __atomic_load_n(ref_ptr, __ATOMIC_RELAXED);
        while (ref_cnt != 0) {
            if (__atomic_compare_exchange_n(
                    ref_ptr, &ref_cnt, ref_cnt + 1u, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                break;
            }
        }
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x21ba300ULL))(self);
    }
}

// ============================================================================
// [2] 0x21b9d60 (473 B) - GXGlobalSingleton56a6c38_EnsureInitializedA
// ============================================================================
void* GXGlobalSingleton56a6c38_EnsureInitializedA() {
    if (void* existing = *reinterpret_cast<void**>(GX_VMA(0x56a6c38ULL)); existing != nullptr) {
        return existing;
    }
    bool guarded_mtx = false;
    if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a5740ULL)) == 0) {
        if (reinterpret_cast<FnIntPtr>(GX_VMA(0x2bbe538ULL))(reinterpret_cast<void*>(GX_VMA(0x56a5740ULL))) != 0) {
            *reinterpret_cast<uint8_t*>(GX_VMA(0x56a573fULL)) = 0;
            guarded_mtx = true;
        }
    }
    if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a573fULL)) == 0) {
        uintptr_t raw_mtx = GX_VMA(0x56a5720ULL);
        uintptr_t align_off = (0ULL - (raw_mtx & 0xFFFFFFFFULL)) & 7ULL;
        auto* mtx = reinterpret_cast<uint8_t*>(raw_mtx + align_off);
        mtx[0x10] = 0;
        *reinterpret_cast<uint64_t*>(mtx) = GX_VMA(0x52b6230ULL);
        bool ok = reinterpret_cast< bool (*)(void*) >(GX_VMA(0x207ee80ULL))(mtx);
        if (!ok) {
            int32_t res = reinterpret_cast<FnIntPtr>(GX_VMA(0x2083fe0ULL))(mtx + 0x08);
            if (res == 0) {
                mtx[0x10] = 1;
            }
        }
        *reinterpret_cast<uint8_t*>(GX_VMA(0x56a573fULL)) = 1;
    }
    if (guarded_mtx) {
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x2bbe558ULL))(reinterpret_cast<void*>(GX_VMA(0x56a5740ULL)));
    }
    if (void* existing = *reinterpret_cast<void**>(GX_VMA(0x56a6c38ULL)); existing != nullptr) {
        return existing;
    }
    bool guarded_obj = false;
    if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c98ULL)) == 0) {
        if (reinterpret_cast<FnIntPtr>(GX_VMA(0x2bbe538ULL))(reinterpret_cast<void*>(GX_VMA(0x56a6c98ULL))) != 0) {
            guarded_obj = true;
        }
    }
    uintptr_t raw_obj = GX_VMA(0x56a6c40ULL);
    uintptr_t obj_off = (0ULL - (raw_obj & 0xFFFFFFFFULL)) & 7ULL;
    auto* obj = reinterpret_cast<uint8_t*>(raw_obj + obj_off);
    *reinterpret_cast<uint64_t*>(obj + 0x00) = GX_VMA(0x53b3ba0ULL);
    *reinterpret_cast<uint64_t*>(obj + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(obj + 0x08) = 0;

    auto** heap_slot = reinterpret_cast<uint8_t**>(GX_VMA(0x5540668ULL));
    uint8_t* heap = *heap_slot;
    if (heap == nullptr) {
        heap = static_cast<uint8_t*>(reinterpret_cast<FnPtrVoid>(GX_VMA(0x207bbf0ULL))()) + 0x458;
        *heap_slot = heap;
    }
    uint64_t heap_caps = 0;
    auto* heap_vtbl = *reinterpret_cast<void (***)(void*, void*, uint32_t)>(heap);
    heap_vtbl[4](&heap_caps, heap, 0);
    if ((heap_caps & 0x20ULL) == 0) {
        reinterpret_cast<void (*)(uint32_t, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
            0, 0x3e, reinterpret_cast<const char*>(GX_VMA(0x4737dc0ULL)));
    }

    uintptr_t obj_off2 = (0ULL - (raw_obj & 0xFFFFFFFFULL)) & 7ULL;
    auto* obj2 = reinterpret_cast<uint8_t*>(raw_obj + obj_off2);
    *reinterpret_cast<uint64_t*>(obj2 + 0x30) = 0;
    *reinterpret_cast<uint64_t*>(obj2 + 0x28) = 0;
    *reinterpret_cast<uint64_t*>(obj2 + 0x20) = 0;
    *reinterpret_cast<uint64_t*>(obj2 + 0x38) = reinterpret_cast<uint64_t>(heap);
    *reinterpret_cast<uint64_t*>(obj2 + 0x00) = GX_VMA(0x53b6d00ULL);
    *reinterpret_cast<uint64_t*>(obj2 + 0x48) = 0;
    *reinterpret_cast<uint64_t*>(obj2 + 0x40) = 0;
    *reinterpret_cast<uint64_t*>(GX_VMA(0x56a6c38ULL)) = reinterpret_cast<uint64_t>(obj2);
    if (guarded_obj) {
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x2bbe558ULL))(reinterpret_cast<void*>(GX_VMA(0x56a6c98ULL)));
    }
    return obj2;
}

// ============================================================================
// [3] 0x21b9b80 (473 B) - GXGlobalSingleton56a6c38_EnsureInitializedB
// ============================================================================
void* GXGlobalSingleton56a6c38_EnsureInitializedB() {
    return GXGlobalSingleton56a6c38_EnsureInitializedA();
}

// ============================================================================
// [4] 0x21b9b50 (46 B) - GXWorkerThreadSyncPrim_DeletingDtor
// ============================================================================
void GXWorkerThreadSyncPrim_DeletingDtor(void* self) {
    *reinterpret_cast<uint64_t*>(self) = GX_VMA(0x53b6c40ULL);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a5d0ULL))(self);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a580ULL))(self);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x2bbe588ULL))(self);
}

// ============================================================================
// [5] 0x21b9b20 (38 B) - GXWorkerThreadSyncPrim_Dtor
// ============================================================================
void GXWorkerThreadSyncPrim_Dtor(void* self) {
    *reinterpret_cast<uint64_t*>(self) = GX_VMA(0x53b6c40ULL);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a5d0ULL))(self);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a580ULL))(self);
}

// ============================================================================
// [6] 0x21b9a80 (13 B) - GXWorkerThreadContext_IsBusy
// ============================================================================
bool GXWorkerThreadContext_IsBusy(const void* self) {
    const auto* base = static_cast<const uint8_t*>(self);
    return *reinterpret_cast<const uint32_t*>(base + 0x528) != 2u;
}

// Executes a popped/stolen GXWorkerTaskPool task; non-`GXParallelForTask` (`0x535fbf0`)
// tasks are recorded into `g_bb_gxpool_partask` by their `vtbl[0]` execute VMA so
// `GxParTaskXRay/f` unmasks 100% of `MainWork` and `MainSpin oth=` tasks.
[[gnu::always_inline]] inline void ExecuteGxPoolTask(void* task, uint32_t worker_id) noexcept {
    auto* vtbl = *reinterpret_cast<FnVoidPtrU32**>(task);
    auto* const rec = g_bb_gxpool_partask;
    if (rec != nullptr &&
        reinterpret_cast<uintptr_t>(vtbl) != GX_VMA(0x535fbf0ULL)) {
        const uint64_t t0 = __rdtsc();
        vtbl[0](task, worker_id);
        rec(reinterpret_cast<uint64_t>(vtbl[0]), __rdtsc() - t0, worker_id, 1u);
        return;
    }
    vtbl[0](task, worker_id);
}

// ============================================================================
// [7] 0x21b9980 (242 B) - GXWorkerThreadContext_ExecuteOneTaskOrSteal
// ============================================================================
void GXWorkerThreadContext_ExecuteOneTaskOrSteal(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    void* task = nullptr;
    uint8_t* own_deque = base + 0x18;
    const uint32_t self_id = *reinterpret_cast<uint32_t*>(base + 0xa0);
    const bool only_294a400 = (self_id >= 6u);
    auto* pool = *reinterpret_cast<uint8_t**>(base + 0x08);

    bool popped = g_gx_fast_deques.Pop(pool, self_id, &task, only_294a400);
    if (!popped && !only_294a400 &&
        __atomic_load_n(reinterpret_cast<const uint64_t*>(base + 0x38), __ATOMIC_ACQUIRE) != 0) {
        popped = reinterpret_cast<FnBoolPtrPtr>(GX_VMA(0xe47b60ULL))(own_deque, &task);
    }
    if (!popped) {
        uint32_t worker_count = *reinterpret_cast<uint32_t*>(pool + 0x08);
        if (worker_count != 0) {
            auto* workers_base = *reinterpret_cast<uint8_t**>(pool + 0x00);
            uint32_t& cursor = g_gx_steal_cursor[(self_id & 31u) * 16u];
            uint32_t start_offset = cursor + 1u;
            if (start_offset >= worker_count) {
                start_offset = 0u;
            }
            cursor = start_offset;
            for (uint32_t i = 0; i < worker_count; ++i) {
                uint32_t target_idx = start_offset + i;
                if (target_idx >= worker_count) {
                    target_idx -= worker_count;
                }
                if (target_idx == self_id) {
                    continue;
                }
                if (g_gx_fast_deques.Steal(pool, target_idx, self_id, &task, only_294a400)) {
                    break;
                }
                if (!only_294a400) {
                    uint8_t* target_worker = workers_base + static_cast<size_t>(target_idx) * 0x530ULL;
                    if (__atomic_load_n(reinterpret_cast<const uint64_t*>(target_worker + 0x38),
                                        __ATOMIC_ACQUIRE) != 0) {
                        bool stolen = reinterpret_cast<FnBoolPtrPtr>(GX_VMA(0xe47d20ULL))(
                            target_worker + 0x18, own_deque);
                        if (stolen ||
                            __atomic_load_n(reinterpret_cast<const uint64_t*>(base + 0x38),
                                            __ATOMIC_ACQUIRE) != 0) {
                            reinterpret_cast<FnBoolPtrPtr>(GX_VMA(0xe47b60ULL))(own_deque, &task);
                            break;
                        }
                        pool = *reinterpret_cast<uint8_t**>(base + 0x08);
                        workers_base = *reinterpret_cast<uint8_t**>(pool + 0x00);
                        worker_count = *reinterpret_cast<uint32_t*>(pool + 0x08);
                    }
                }
            }
        }
    }

    if (task != nullptr) {
        if (only_294a400) {
            gx_adhoc_opt::AddExtraWorkerTasks(1ULL);
        }
        ExecuteGxPoolTask(task, self_id);
    }
}

// ============================================================================
// [8] 0x21b9760 (534 B) - GXWorkerThreadContext_ThreadMainLoop
// ============================================================================
void GXWorkerThreadContext_ThreadMainLoop(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    auto* pool = *reinterpret_cast<uint8_t**>(base + 0x08);
    if (pool == nullptr) {
        return;
    }

    void* listener = *reinterpret_cast<void**>(pool + 0x38);
    if (listener != nullptr) {
        auto* l_vtbl = *reinterpret_cast<FnVoidPtrU32**>(listener);
        l_vtbl[1](listener, *reinterpret_cast<uint32_t*>(base + 0xa0));
    }

    uint8_t* fs_base = gx_read_fs_base();
    uint64_t tls_off = static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL));
    *reinterpret_cast<void**>(fs_base + tls_off) = self;

    *reinterpret_cast<uint32_t*>(base + 0x528) = 2u;
    pool = *reinterpret_cast<uint8_t**>(base + 0x08);
    void* idle_sem = *reinterpret_cast<void**>(pool + 0x28);
    if (idle_sem != nullptr) {
        reinterpret_cast<FnVoidPtrInt>(GX_VMA(0x263b0d0ULL))(idle_sem, 1);
        pool = *reinterpret_cast<uint8_t**>(base + 0x08);
    }

    const uint32_t worker_id = *reinterpret_cast<uint32_t*>(base + 0xa0);
    g_gx_fast_wake.MarkIdle(pool, worker_id);
    __atomic_fetch_add(reinterpret_cast<uint32_t*>(pool + 0x18), 1u, __ATOMIC_SEQ_CST);
    pool = *reinterpret_cast<uint8_t**>(base + 0x08);
    void* wake_sem = *reinterpret_cast<void**>(pool + 0x20);
    g_gx_fast_wake.Wait(pool, worker_id, wake_sem);

    *reinterpret_cast<uint32_t*>(base + 0x528) = 3u;
    pool = *reinterpret_cast<uint8_t**>(base + 0x08);

    if (*reinterpret_cast<uint8_t*>(pool + 0x30) == 0) {
        uint8_t* own_deque = base + 0x18;
        void* task = nullptr;
        const bool only_294a400 = (worker_id >= 6u);
        uint32_t steal_cursor = worker_id;

        for (;;) {
            while (g_gx_fast_deques.Pop(pool, worker_id, &task, only_294a400)) {
                if (only_294a400) {
                    gx_adhoc_opt::AddExtraWorkerTasks(1ULL);
                }
                ExecuteGxPoolTask(task, worker_id);
            }
            if (!only_294a400) {
                while (__atomic_load_n(reinterpret_cast<const uint64_t*>(base + 0x38),
                                       __ATOMIC_ACQUIRE) != 0 &&
                       reinterpret_cast<FnBoolPtrPtr>(GX_VMA(0xe47b60ULL))(own_deque, &task)) {
                    ExecuteGxPoolTask(task, worker_id);
                }
            }

            pool = *reinterpret_cast<uint8_t**>(base + 0x08);
            uint32_t worker_count = *reinterpret_cast<uint32_t*>(pool + 0x08);
            bool stole_work = false;

            if (worker_count != 0) {
                auto* workers_base = *reinterpret_cast<uint8_t**>(pool + 0x00);
                ++steal_cursor;
                if (steal_cursor >= worker_count) {
                    steal_cursor = 0u;
                }
                const uint32_t start_offset = steal_cursor;
                for (uint32_t i = 0; i < worker_count; ++i) {
                    uint32_t target_idx = start_offset + i;
                    if (target_idx >= worker_count) {
                        target_idx -= worker_count;
                    }
                    if (target_idx == worker_id) {
                        continue;
                    }
                    void* stolen_task = nullptr;
                    if (g_gx_fast_deques.Steal(pool, target_idx, worker_id, &stolen_task, only_294a400)) {
                        if (only_294a400) {
                            gx_adhoc_opt::AddExtraWorkerTasks(1ULL);
                        }
                        ExecuteGxPoolTask(stolen_task, worker_id);
                        stole_work = true;
                        break;
                    }
                    if (!only_294a400) {
                        uint8_t* target_worker = workers_base + static_cast<size_t>(target_idx) * 0x530ULL;
                        if (__atomic_load_n(reinterpret_cast<const uint64_t*>(target_worker + 0x38),
                                            __ATOMIC_ACQUIRE) != 0) {
                            bool stolen = reinterpret_cast<FnBoolPtrPtr>(GX_VMA(0xe47d20ULL))(
                                target_worker + 0x18, own_deque);
                            if (stolen ||
                                __atomic_load_n(reinterpret_cast<const uint64_t*>(base + 0x38),
                                                __ATOMIC_ACQUIRE) != 0) {
                                stole_work = true;
                                break;
                            }
                            pool = *reinterpret_cast<uint8_t**>(base + 0x08);
                            workers_base = *reinterpret_cast<uint8_t**>(pool + 0x00);
                            worker_count = *reinterpret_cast<uint32_t*>(pool + 0x08);
                        }
                    }
                }
            }

            if (stole_work) {
                continue;
            }

            *reinterpret_cast<uint32_t*>(base + 0x528) = 2u;
            pool = *reinterpret_cast<uint8_t**>(base + 0x08);
            idle_sem = *reinterpret_cast<void**>(pool + 0x28);
            if (idle_sem != nullptr) {
                reinterpret_cast<FnVoidPtrInt>(GX_VMA(0x263b0d0ULL))(idle_sem, 1);
                pool = *reinterpret_cast<uint8_t**>(base + 0x08);
            }

            g_gx_last_idle_worker.store(worker_id, std::memory_order_relaxed);
            g_gx_fast_wake.MarkIdle(pool, worker_id);
            __atomic_fetch_add(reinterpret_cast<uint32_t*>(pool + 0x18), 1u, __ATOMIC_SEQ_CST);
            pool = *reinterpret_cast<uint8_t**>(base + 0x08);
            wake_sem = *reinterpret_cast<void**>(pool + 0x20);
            g_gx_fast_wake.Wait(pool, worker_id, wake_sem);

            *reinterpret_cast<uint32_t*>(base + 0x528) = 3u;
            pool = *reinterpret_cast<uint8_t**>(base + 0x08);
            if (*reinterpret_cast<uint8_t*>(pool + 0x30) != 0) {
                break;
            }
        }
    }

    listener = *reinterpret_cast<void**>(pool + 0x38);
    if (listener != nullptr) {
        auto* l_vtbl = *reinterpret_cast<FnVoidPtrU32**>(listener);
        l_vtbl[2](listener, *reinterpret_cast<uint32_t*>(base + 0xa0));
    }
}

// ============================================================================
// [9] 0x21b9720 (54 B) - GXWorkerThreadContext_PushTaskOrEnqueue
// ============================================================================
void GXWorkerThreadContext_PushTaskOrEnqueue(void* self, void* task) {
    auto* base = static_cast<uint8_t*>(self);
    auto* task_vtbl = *reinterpret_cast<bool (***)(void*, void*)>(task);
    void* pool = *reinterpret_cast<void**>(base + 0x08);
    if (task_vtbl[3](task, pool)) {
        return;
    }
    const uint32_t w_id = *reinterpret_cast<uint32_t*>(base + 0xa0);
    if (!g_gx_fast_deques.Push(pool, w_id, task)) {
        reinterpret_cast<void (*)(void*, void*)>(GX_VMA(0xe47ab0ULL))(base + 0x18, task);
    }
}

// ============================================================================
// [10] 0x21b9710 (9 B) - GXWorkerThreadContext_PopTask
// ============================================================================
bool GXWorkerThreadContext_PopTask(void* self, void* out_task) {
    auto* base = static_cast<uint8_t*>(self);
    void* pool = *reinterpret_cast<void**>(base + 0x08);
    const uint32_t w_id = *reinterpret_cast<uint32_t*>(base + 0xa0);
    if (g_gx_fast_deques.Pop(pool, w_id, static_cast<void**>(out_task), w_id >= 6u)) {
        return true;
    }
    return reinterpret_cast<FnBoolPtrPtr>(GX_VMA(0xe47b60ULL))(base + 0x18, out_task);
}

// ============================================================================
// [11] 0x21b9700 (9 B) - GXWorkerThreadContext_EnqueueTask
// ============================================================================
void GXWorkerThreadContext_EnqueueTask(void* self, void* task) {
    auto* base = static_cast<uint8_t*>(self);
    void* pool = *reinterpret_cast<void**>(base + 0x08);
    const uint32_t w_id = *reinterpret_cast<uint32_t*>(base + 0xa0);
    if (!g_gx_fast_deques.Push(pool, w_id, task)) {
        reinterpret_cast<void (*)(void*, void*)>(GX_VMA(0xe47ab0ULL))(base + 0x18, task);
    }
}

// ============================================================================
// [12] 0x21b96f0 (9 B) - GXWorkerThreadContext_SignalSyncPrim
// ============================================================================
void GXWorkerThreadContext_SignalSyncPrim(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a670ULL))(base + 0x80);
}

// ============================================================================
// [13] 0x21b9430 (704 B) - GXWorkerThreadContext_InitializeMasterWorker
// ============================================================================
void GXWorkerThreadContext_InitializeMasterWorker(void* self, void* pool) {
    auto* base = static_cast<uint8_t*>(self);
    *reinterpret_cast<void**>(base + 0x08) = pool;
    *reinterpret_cast<uint32_t*>(base + 0xa0) = 0;

    uint8_t* fs_base = gx_read_fs_base();
    uint64_t tls_heap_off = static_cast<uint64_t>(gx_guest_tls_offset(0x53e4568ULL));
    auto* tls_ctx = *reinterpret_cast<uint8_t**>(fs_base + tls_heap_off);
    if (tls_ctx == nullptr) {
        reinterpret_cast< void (*)() >(GX_VMA(0x207d250ULL))();
        fs_base = gx_read_fs_base();
        tls_ctx = *reinterpret_cast<uint8_t**>(fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4568ULL)));
    }

    uint8_t* str_heap = tls_ctx + 0x28;
    uint64_t heap_caps = 0;
    {
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*, uint32_t)>(str_heap);
        h_vtbl[4](&heap_caps, str_heap, 0);
    }
    if ((heap_caps & 0x20ULL) == 0) {
        reinterpret_cast<void (*)(uint32_t, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
            0, 0x3e, reinterpret_cast<const char*>(GX_VMA(0x4737dc0ULL)));
    }

    struct LocalString {
        uint64_t vtable_pad;
        char     buf[16];
        uint64_t length;
        uint64_t capacity;
        uint8_t* allocator;
        uint8_t  flag;
    } worker_name{};
    worker_name.allocator = str_heap;
    worker_name.capacity = 0x0f;
    worker_name.length = 0;
    worker_name.buf[0] = '\0';
    worker_name.flag = 0;

    reinterpret_cast<void (*)(void*, const char*, uint32_t)>(GX_VMA(0x27fa660ULL))(
        &worker_name,
        reinterpret_cast<const char*>(GX_VMA(0x494023bULL)), // "GXWorker:%d"
        *reinterpret_cast<uint32_t*>(base + 0xa0));

    *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
    uint64_t self_pthread = reinterpret_cast<FnU64Void>(GX_VMA(0x2bbfe78ULL))();
    *reinterpret_cast<uint64_t*>(base + 0xa8) = self_pthread;

    auto* sys_heap = *reinterpret_cast<uint8_t**>(GX_VMA(0x5540680ULL));
    if (sys_heap != nullptr) {
        auto* s_vtbl = *reinterpret_cast<void* (***)(void*, size_t)>(sys_heap);
        auto* arena_mem = static_cast<uint8_t*>(s_vtbl[10](sys_heap, 0x60000ULL));
        *reinterpret_cast<uint8_t**>(base + 0xc0) = arena_mem;
        if (arena_mem != nullptr) {
            *reinterpret_cast<uint8_t**>(base + 0xb0) = sys_heap;
            uint8_t* bitmap_ptr = base + 0xd8;
            uintptr_t aligned_start = (reinterpret_cast<uintptr_t>(arena_mem) + 0x17ULL) & ~0xFULL;
            uintptr_t aligned_end = (reinterpret_cast<uintptr_t>(arena_mem) + 0x5fff8ULL) & ~0xFULL;
            if ((aligned_end - aligned_start) < 0x40ULL) {
                std::memset(bitmap_ptr, 0, 0x440);
                auto* free_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
                free_vtbl[14](sys_heap, arena_mem);
                *reinterpret_cast<uint64_t*>(base + 0xc0) = 0;
            } else {
                uint8_t* r8_ptr = base + 0xb0;
                *reinterpret_cast<uintptr_t*>(base + 0xe0) = aligned_start;
                *reinterpret_cast<uintptr_t*>(base + 0xe8) = aligned_end;

                uint8_t* bins_base = base + 0x100;
                for (size_t off = 0; off < 0x400; off += 0x10) {
                    uint8_t* self_bin = bins_base + off - 0x10;
                    *reinterpret_cast<uint8_t**>(bins_base + off + 0x08) = self_bin;
                    *reinterpret_cast<uint8_t**>(bins_base + off + 0x00) = self_bin;
                }

                auto* first_blk = reinterpret_cast<uint8_t*>(aligned_start - 0x10ULL);
                auto* last_blk = reinterpret_cast<uint8_t*>(aligned_end - 0x10ULL);
                *reinterpret_cast<uintptr_t*>(aligned_start - 0x08ULL) =
                    reinterpret_cast<uintptr_t>(last_blk) | 2ULL;
                *reinterpret_cast<uint8_t**>(aligned_end - 0x10ULL) = first_blk;
                *reinterpret_cast<uintptr_t*>(aligned_end - 0x08ULL) =
                    reinterpret_cast<uintptr_t>(first_blk) | 1ULL;

                *reinterpret_cast<uint8_t**>(base + 0x500) = first_blk;
                *reinterpret_cast<uint8_t**>(base + 0x508) = last_blk;
                uintptr_t usable_bytes = static_cast<uintptr_t>(last_blk - first_blk);
                *reinterpret_cast<uintptr_t*>(base + 0xf0) = usable_bytes;
                *reinterpret_cast<uintptr_t*>(base + 0x510) = usable_bytes;
                *reinterpret_cast<uint64_t*>(base + 0xf8) = 0;
                *reinterpret_cast<uint64_t*>(base + 0xd8) = 0;

                uint32_t lz = static_cast<uint32_t>(__builtin_ia32_lzcnt_u64(usable_bytes));
                uint32_t bin_idx = 0x3fu - lz;
                size_t bin_off = static_cast<size_t>(bin_idx) << 4;
                uint8_t* bin_sentinel = base + bin_off + 0xf0;
                auto* prev_head = *reinterpret_cast<uint8_t**>(base + bin_off + 0x108);
                *reinterpret_cast<uint8_t**>(base + bin_off + 0x108) = first_blk;
                *reinterpret_cast<uint8_t**>(aligned_start + 0x00) = bin_sentinel;
                *reinterpret_cast<uint8_t**>(aligned_start + 0x08) = prev_head;
                *reinterpret_cast<uint8_t**>(prev_head + 0x10) = first_blk;
                if (prev_head == bin_sentinel) {
                    *reinterpret_cast<uint64_t*>(bitmap_ptr) |= (1ULL << bin_idx);
                }

                *reinterpret_cast<uint32_t*>(base + 0x520) = 0;
                *reinterpret_cast<uint8_t**>(base + 0xd0) = r8_ptr;
                void* cur_arena = *reinterpret_cast<void**>(base + 0xc0);
                void* mgr = reinterpret_cast<FnPtrVoid>(GX_VMA(0x207bbf0ULL))();
                reinterpret_cast<void (*)(void*, void*, void*, uint32_t)>(GX_VMA(0x207c000ULL))(
                    mgr, base + 0xc8, cur_arena, 0x60000u);
            }
        }
    }

    *reinterpret_cast<uint32_t*>(base + 0x48) = *reinterpret_cast<uint32_t*>(base + 0xa0);
    fs_base = gx_read_fs_base();
    *reinterpret_cast<void**>(fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL))) = self;

    if (worker_name.capacity >= 0x10ULL) {
        void* heap_obj = worker_name.allocator;
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(heap_obj);
        h_vtbl[14](heap_obj, *reinterpret_cast<void**>(worker_name.buf));
    }
}

// ============================================================================
// [14] 0x21b9110 (789 B) - GXWorkerThreadContext_InitializeAndSpawnWorker
// ============================================================================
void GXWorkerThreadContext_InitializeAndSpawnWorker(
    void* self, void* pool, uint64_t stack_size, uint32_t worker_id, uint64_t affinity_mask) {
    auto* base = static_cast<uint8_t*>(self);
    *reinterpret_cast<void**>(base + 0x08) = pool;
    *reinterpret_cast<uint32_t*>(base + 0xa0) = worker_id;

    uint8_t* fs_base = gx_read_fs_base();
    auto* tls_ctx = *reinterpret_cast<uint8_t**>(fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4568ULL)));
    if (tls_ctx == nullptr) {
        reinterpret_cast< void (*)() >(GX_VMA(0x207d250ULL))();
        fs_base = gx_read_fs_base();
        tls_ctx = *reinterpret_cast<uint8_t**>(fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4568ULL)));
    }

    uint8_t* str_heap = tls_ctx + 0x28;
    uint64_t heap_caps = 0;
    {
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*, uint32_t)>(str_heap);
        h_vtbl[4](&heap_caps, str_heap, 0);
    }
    if ((heap_caps & 0x20ULL) == 0) {
        reinterpret_cast<void (*)(uint32_t, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
            0, 0x3e, reinterpret_cast<const char*>(GX_VMA(0x4737dc0ULL)));
    }

    struct LocalString {
        uint64_t vtable_pad;
        char     buf[16];
        uint64_t length;
        uint64_t capacity;
        uint8_t* allocator;
        uint8_t  flag;
    } worker_name{};
    worker_name.allocator = str_heap;
    worker_name.capacity = 0x0f;
    worker_name.length = 0;
    worker_name.buf[0] = '\0';
    worker_name.flag = 0;

    reinterpret_cast<void (*)(void*, const char*, uint32_t)>(GX_VMA(0x27fa660ULL))(
        &worker_name,
        reinterpret_cast<const char*>(GX_VMA(0x494023bULL)), // "GXWorker:%d"
        worker_id);

    auto** sys_heap_slot = reinterpret_cast<uint8_t**>(GX_VMA(0x5540680ULL));
    uint8_t* sys_heap = *sys_heap_slot;
    void* thread_obj = nullptr;
    {
        auto* s_vtbl = *reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap);
        void* raw_thr = s_vtbl[11](sys_heap, 0xc8ULL, 0x08ULL);
        if (raw_thr != nullptr) {
            const char* c_name = (worker_name.capacity >= 0x10ULL)
                ? *reinterpret_cast<const char**>(worker_name.buf)
                : worker_name.buf;
            reinterpret_cast<void (*)(void*, void*, uint64_t, uint64_t, const char*, uint32_t)>(GX_VMA(0x208afe0ULL))(
                raw_thr, self, stack_size, affinity_mask, c_name, 0);
            thread_obj = raw_thr;
        }
    }

    *reinterpret_cast<void**>(base + 0x10) = thread_obj;
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x208b9e0ULL))(thread_obj);
    auto* thr_bytes = *reinterpret_cast<uint8_t**>(base + 0x10);
    *reinterpret_cast<uint64_t*>(base + 0xa8) = *reinterpret_cast<uint64_t*>(thr_bytes + 0x18);

    sys_heap = *sys_heap_slot;
    if (sys_heap != nullptr) {
        auto* s_vtbl = *reinterpret_cast<void* (***)(void*, size_t)>(sys_heap);
        auto* arena_mem = static_cast<uint8_t*>(s_vtbl[10](sys_heap, 0x60000ULL));
        *reinterpret_cast<uint8_t**>(base + 0xc0) = arena_mem;
        if (arena_mem != nullptr) {
            *reinterpret_cast<uint8_t**>(base + 0xb0) = sys_heap;
            uint8_t* bitmap_ptr = base + 0xd8;
            uintptr_t aligned_start = (reinterpret_cast<uintptr_t>(arena_mem) + 0x17ULL) & ~0xFULL;
            uintptr_t aligned_end = (reinterpret_cast<uintptr_t>(arena_mem) + 0x5fff8ULL) & ~0xFULL;
            if ((aligned_end - aligned_start) < 0x40ULL) {
                std::memset(bitmap_ptr, 0, 0x440);
                auto* free_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
                free_vtbl[14](sys_heap, arena_mem);
                *reinterpret_cast<uint64_t*>(base + 0xc0) = 0;
            } else {
                uint8_t* r8_ptr = base + 0xb0;
                *reinterpret_cast<uintptr_t*>(base + 0xe0) = aligned_start;
                *reinterpret_cast<uintptr_t*>(base + 0xe8) = aligned_end;

                uint8_t* bins_base = base + 0x100;
                for (size_t off = 0; off < 0x400; off += 0x10) {
                    uint8_t* self_bin = bins_base + off - 0x10;
                    *reinterpret_cast<uint8_t**>(bins_base + off + 0x08) = self_bin;
                    *reinterpret_cast<uint8_t**>(bins_base + off + 0x00) = self_bin;
                }

                auto* first_blk = reinterpret_cast<uint8_t*>(aligned_start - 0x10ULL);
                auto* last_blk = reinterpret_cast<uint8_t*>(aligned_end - 0x10ULL);
                *reinterpret_cast<uintptr_t*>(aligned_start - 0x08ULL) =
                    reinterpret_cast<uintptr_t>(last_blk) | 2ULL;
                *reinterpret_cast<uint8_t**>(aligned_end - 0x10ULL) = first_blk;
                *reinterpret_cast<uintptr_t*>(aligned_end - 0x08ULL) =
                    reinterpret_cast<uintptr_t>(first_blk) | 1ULL;

                *reinterpret_cast<uint8_t**>(base + 0x500) = first_blk;
                *reinterpret_cast<uint8_t**>(base + 0x508) = last_blk;
                uintptr_t usable_bytes = static_cast<uintptr_t>(last_blk - first_blk);
                *reinterpret_cast<uintptr_t*>(base + 0xf0) = usable_bytes;
                *reinterpret_cast<uintptr_t*>(base + 0x510) = usable_bytes;
                *reinterpret_cast<uint64_t*>(base + 0xf8) = 0;
                *reinterpret_cast<uint64_t*>(base + 0xd8) = 0;

                uint32_t lz = static_cast<uint32_t>(__builtin_ia32_lzcnt_u64(usable_bytes));
                uint32_t bin_idx = 0x3fu - lz;
                size_t bin_off = static_cast<size_t>(bin_idx) << 4;
                uint8_t* bin_sentinel = base + bin_off + 0xf0;
                auto* prev_head = *reinterpret_cast<uint8_t**>(base + bin_off + 0x108);
                *reinterpret_cast<uint8_t**>(base + bin_off + 0x108) = first_blk;
                *reinterpret_cast<uint8_t**>(aligned_start + 0x00) = bin_sentinel;
                *reinterpret_cast<uint8_t**>(aligned_start + 0x08) = prev_head;
                *reinterpret_cast<uint8_t**>(prev_head + 0x10) = first_blk;
                if (prev_head == bin_sentinel) {
                    *reinterpret_cast<uint64_t*>(bitmap_ptr) |= (1ULL << bin_idx);
                }

                *reinterpret_cast<uint32_t*>(base + 0x520) = 0;
                *reinterpret_cast<uint8_t**>(base + 0xd0) = r8_ptr;
                void* cur_arena = *reinterpret_cast<void**>(base + 0xc0);
                void* mgr = reinterpret_cast<FnPtrVoid>(GX_VMA(0x207bbf0ULL))();
                reinterpret_cast<void (*)(void*, void*, void*, uint32_t)>(GX_VMA(0x207c000ULL))(
                    mgr, base + 0xc8, cur_arena, 0x60000u);
            }
        }
    }

    *reinterpret_cast<uint32_t*>(base + 0x48) = *reinterpret_cast<uint32_t*>(base + 0xa0);
    if (worker_name.capacity >= 0x10ULL) {
        void* heap_obj = worker_name.allocator;
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(heap_obj);
        h_vtbl[14](heap_obj, *reinterpret_cast<void**>(worker_name.buf));
    }
}

// ============================================================================
// [15] 0x21b90a0 (110 B) - GXWorkerThreadContext_JoinAndDestroyThread
// ============================================================================
void GXWorkerThreadContext_JoinAndDestroyThread(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    auto* thr = *reinterpret_cast<uint8_t**>(base + 0x10);
    if (thr != nullptr) {
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a670ULL))(base + 0x80);
        thr = *reinterpret_cast<uint8_t**>(base + 0x10);
        reinterpret_cast<void (*)(void*, uint32_t)>(GX_VMA(0x263b6a0ULL))(thr + 0x08, 0xFFFFFFFFu);
        thr = *reinterpret_cast<uint8_t**>(base + 0x10);
        if (thr != nullptr) {
            void* owner_heap = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(thr);
            auto* thr_vtbl = *reinterpret_cast<FnVoidPtr**>(thr);
            thr_vtbl[1](thr);
            auto* heap_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_heap);
            heap_vtbl[14](owner_heap, thr);
            *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
        }
    }
}

// ============================================================================
// [16] 0x21b8f50 (330 B) - GXWorkerThreadContext_Dtor
// ============================================================================
void GXWorkerThreadContext_Dtor(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    *reinterpret_cast<uint64_t*>(base + 0x00) = GX_VMA(0x535fc20ULL);

    if (*reinterpret_cast<uint64_t*>(base + 0x10) != 0) {
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a670ULL))(base + 0x80);
        auto* thr = *reinterpret_cast<uint8_t**>(base + 0x10);
        reinterpret_cast<void (*)(void*, uint32_t)>(GX_VMA(0x263b6a0ULL))(thr + 0x08, 0xFFFFFFFFu);
        thr = *reinterpret_cast<uint8_t**>(base + 0x10);
        if (thr != nullptr) {
            void* owner_heap = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(thr);
            auto* thr_vtbl = *reinterpret_cast<FnVoidPtr**>(thr);
            thr_vtbl[1](thr);
            auto* heap_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_heap);
            heap_vtbl[14](owner_heap, thr);
            *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
        }
    }

    if (*reinterpret_cast<uint64_t*>(base + 0xe0) != 0) {
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x207b8c0ULL))(base + 0xc8);
        uint8_t* bins_base = base + 0x100;
        for (size_t off = 0; off < 0x400; off += 0x10) {
            *reinterpret_cast<uint64_t*>(bins_base + off + 0x08) = 0;
            *reinterpret_cast<uint64_t*>(bins_base + off + 0x00) = 0;
        }
        *reinterpret_cast<uint64_t*>(base + 0xe8) = 0;
        *reinterpret_cast<uint64_t*>(base + 0xe0) = 0;

        void* arena_heap = *reinterpret_cast<void**>(base + 0xb0);
        if (arena_heap != nullptr) {
            auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(arena_heap);
            h_vtbl[14](arena_heap, *reinterpret_cast<void**>(base + 0xc0));
            *reinterpret_cast<uint64_t*>(base + 0xb0) = 0;
            *reinterpret_cast<uint64_t*>(base + 0xc0) = 0;
        }
    }

    uint8_t* sync_prim = base + 0x80;
    *reinterpret_cast<uint64_t*>(sync_prim) = GX_VMA(0x53b6c40ULL);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a5d0ULL))(sync_prim);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a580ULL))(sync_prim);

    GXWorkStealingDeque_Dtor(base + 0x18);
}

// ============================================================================
// [17] 0x21b8f30 (28 B) - GXWorkerThreadContext_DeletingDtor
// ============================================================================
void GXWorkerThreadContext_DeletingDtor(void* self) {
    GXWorkerThreadContext_Dtor(self);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x2bbe588ULL))(self);
}

// ============================================================================
// [18] 0x21b8e40 (226 B) - GXWorkerThreadContext_Ctor
// ============================================================================
void GXWorkerThreadContext_Ctor(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    *reinterpret_cast<uint64_t*>(base + 0x00) = GX_VMA(0x535fc20ULL);
    *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x08) = 0;
    reinterpret_cast<FnVoidPtr>(GX_VMA(0xe47a50ULL))(base + 0x18);

    uint8_t* sync_prim = base + 0x80;
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a510ULL))(sync_prim);
    *reinterpret_cast<uint64_t*>(sync_prim) = GX_VMA(0x53b6c40ULL);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a610ULL))(sync_prim);

    *reinterpret_cast<uint32_t*>(base + 0xa0) = 0;
    *reinterpret_cast<uint64_t*>(base + 0xa8) = 0;
    *reinterpret_cast<uint64_t*>(base + 0xc8) = GX_VMA(0x53b5110ULL);
    std::memset(base + 0xd0, 0, 0x448);
    *reinterpret_cast<uint64_t*>(base + 0x518) = GX_VMA(0x52b5dd0ULL);
    *reinterpret_cast<uint64_t*>(base + 0xb0) = 0;
    *reinterpret_cast<uint32_t*>(base + 0xb8) =
        reinterpret_cast< uint32_t (*)() >(GX_VMA(0x207b9f0ULL))();
    *reinterpret_cast<uint64_t*>(base + 0xc0) = 0;
    *reinterpret_cast<uint32_t*>(base + 0x520) = 0;
    *reinterpret_cast<void**>(base + 0xd0) = base + 0xb0;
    *reinterpret_cast<uint32_t*>(base + 0x528) = 0;
}

// ============================================================================
// [19] 0x21b8e20 (22 B) - GXWorkerThreadContext_GetCurrentThreadContext
// ============================================================================
void* GXWorkerThreadContext_GetCurrentThreadContext() {
    uint8_t* fs_base = gx_read_fs_base();
    uint64_t tls_off = static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL));
    return *reinterpret_cast<void**>(fs_base + tls_off);
}

// ============================================================================
// [20] 0x21b8bc0 (594 B) - GXWorkStealingDeque_Dtor
// ============================================================================
void GXWorkStealingDeque_Dtor(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    auto destroy_mtx = [](uint8_t* mtx_obj) {
        *reinterpret_cast<uint64_t*>(mtx_obj + 0x00) = GX_VMA(0x52b6230ULL);
        if (reinterpret_cast< bool (*)(void*) >(GX_VMA(0x207ee80ULL))(mtx_obj) || mtx_obj[0x10] != 0) {
            uint32_t err = static_cast<uint32_t>(
                reinterpret_cast<FnIntPtr>(GX_VMA(0x2bbfee8ULL))(mtx_obj + 0x08));
            if (err != 0x80020010u) {
                if (err != 0) {
                    if (err == 0x80020016u) {
                        reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                            reinterpret_cast<const char*>(GX_VMA(0x493c20eULL)),
                            0x55,
                            reinterpret_cast<const char*>(GX_VMA(0x493c275ULL)));
                    }
                    reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                        reinterpret_cast<const char*>(GX_VMA(0x493c20eULL)),
                        0x57,
                        reinterpret_cast<const char*>(GX_VMA(0x493c2aeULL)));
                }
                mtx_obj[0x10] = 0;
            }
        }
        *reinterpret_cast<uint64_t*>(mtx_obj + 0x00) = GX_VMA(0x53b2fa0ULL);
    };

    destroy_mtx(base + 0x50);
    destroy_mtx(base + 0x38);

    void* saved_alloc = *reinterpret_cast<void**>(base + 0x28);
    if (*reinterpret_cast<uint64_t*>(base + 0x20) != 0) {
        *reinterpret_cast<uint64_t*>(base + 0x20) = 0;
        *reinterpret_cast<uint64_t*>(base + 0x18) = 0;
    }

    uint64_t seg_count = *reinterpret_cast<uint64_t*>(base + 0x10);
    while (seg_count != 0) {
        auto* seg_array = *reinterpret_cast<void***>(base + 0x08);
        void* seg_ptr = seg_array[seg_count - 1];
        --seg_count;
        if (seg_ptr != nullptr) {
            void* cur_alloc = *reinterpret_cast<void**>(base + 0x28);
            auto* a_vtbl = *reinterpret_cast<void (***)(void*, void*)>(cur_alloc);
            a_vtbl[14](cur_alloc, seg_ptr);
        }
    }

    void* seg_array_buf = *reinterpret_cast<void**>(base + 0x08);
    if (seg_array_buf != nullptr) {
        auto* a_vtbl = *reinterpret_cast<void (***)(void*, void*)>(saved_alloc);
        a_vtbl[14](saved_alloc, seg_array_buf);
    }
    *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x08) = 0;

    void* main_buf = *reinterpret_cast<void**>(base + 0x00);
    void* cur_alloc = *reinterpret_cast<void**>(base + 0x28);
    {
        auto* a_vtbl = *reinterpret_cast<void (***)(void*, void*)>(cur_alloc);
        a_vtbl[14](cur_alloc, main_buf);
    }
    *reinterpret_cast<uint64_t*>(base + 0x00) = 0;
}

// Thread-safe lock-free CCD-0 round-robin fast-deque submitter for non-`0x294a400` internal
// callers (e.g. `0x2295500` BVH/shadow culling listener dispatcher `0x22956b0`), eliminating
// Worker-0 legacy double-mutex `0xe47ab0` serialization and `t0` skew.
__attribute__((visibility("hidden"))) bool GX_SYSV_ABI gx_worker_pool_submit_fast_c0(
    void* pool, void* task) noexcept {
    if (pool == nullptr || task == nullptr) {
        return false;
    }
    auto* base = static_cast<uint8_t*>(pool);
    const uint32_t worker_cnt = *reinterpret_cast<const uint32_t*>(base + 0x08);
    if (worker_cnt == 0u) {
        return false;
    }
    const uint32_t primary_cnt = GetBasePrimaryWorkerCap(worker_cnt);
    if (primary_cnt == 0u) {
        return false;
    }
    static std::atomic<uint32_t> s_c0_rr{0u};
    const uint32_t w_idx = s_c0_rr.fetch_add(1u, std::memory_order_relaxed) % primary_cnt;
    return g_gx_fast_deques.Push(pool, w_idx, task);
}

// Returns the current GX worker thread's slot index (`0..15`, 0 on MOMainThread / fallback).
// Uses guest TLS `0x53e4658` (+0 B static PT_TLS), safe on Linux ELF and Windows COFF64.
__attribute__((visibility("hidden"))) uint32_t GX_SYSV_ABI gx_worker_pool_current_slot() noexcept {
    uint8_t* fs_base = gx_read_fs_base();
    auto* cur_worker = *reinterpret_cast<uint8_t* const*>(
        fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL)));
    if (cur_worker == nullptr) {
        return 0u;
    }
    const uint32_t wid = *reinterpret_cast<const uint32_t*>(cur_worker + 0xa0);
    return (wid < 16u) ? wid : 0u;
}

// ============================================================================
// [21] 0x21b8af0 (63 B) - GXWorkerTaskPool_SubmitTaskToWorker
// ============================================================================
void GXWorkerTaskPool_SubmitTaskToWorker(void* self, void* task, uint32_t worker_id) {
    auto* base = static_cast<uint8_t*>(self);
    auto* workers_base = *reinterpret_cast<uint8_t**>(base + 0x00);
    const uint32_t worker_cnt = *reinterpret_cast<uint32_t*>(base + 0x08);
    auto* push_fn = reinterpret_cast<void (*)(void*, void*)>(GX_VMA(0xe47ab0ULL));

    auto push_to_worker = [&](uint32_t w_idx, void* t_ptr) noexcept {
        if (!g_gx_fast_deques.Push(self, w_idx, t_ptr)) {
            uint8_t* dst_deque = workers_base + static_cast<size_t>(w_idx) * 0x530ULL + 0x18ULL;
            push_fn(dst_deque, t_ptr);
        }
    };

    // When idle (`base[0x68] == 0`), `0xec7810` submits all `0x294a400` deferred-draw range tasks
    // directly here. Split large chunks into balanced sub-chunks and pre-distribute round-robin
    // across ALL active workers (including extra PC workers `6..worker_cnt-1`) so every worker
    // wakes with local work and `MainSpin` / stragglers vanish.
    if (*reinterpret_cast<uint8_t*>(base + 0x68) == 0 && worker_cnt > 1u && IsTask294a400(task)) {
        auto* t = static_cast<uint8_t*>(task);
        void* cb = *reinterpret_cast<void**>(t + 0x08);
        static uint32_t s_rr_294a400 = 0u;
        if (*reinterpret_cast<uint8_t*>(base + 0x31) == 0u) {
            s_rr_294a400 = 0u;
            g_gx_294_batch_items = 0u;
            if (g_gx_294_prev_items >= 240u) {
                g_gx_294_use_extra = true;
            } else if (g_gx_294_prev_items < 200u) {
                g_gx_294_use_extra = false;
            }
        }
        const int32_t orig_start = *reinterpret_cast<int32_t*>(t + 0x10);
        const int32_t orig_end = *reinterpret_cast<int32_t*>(t + 0x14);
        const int32_t orig_grain = *reinterpret_cast<int32_t*>(t + 0x18);
        const int32_t total_items = orig_end - orig_start;
        if (total_items > 0) {
            g_gx_294_batch_items += static_cast<uint32_t>(total_items);
            if (g_gx_294_batch_items >= 240u) {
                g_gx_294_use_extra = true;
            }
        }
        const uint32_t base_primary = GetBasePrimaryWorkerCap(worker_cnt);
        const uint32_t eff_workers =
            (worker_cnt > 6u && g_gx_294_use_extra) ? worker_cnt : base_primary;
        if (eff_workers > 6u) {
            g_gx_batch_allow_extra.store(1u, std::memory_order_release);
        }

        // Keep proven 14/12/8 chunking + full worker_cnt round-robin pre-distribution:
        // live A/B (20261210_091149.log) proved 12/14/6 + CCD-0-only staging raised 0x294a400
        // from 58c/4.75ms -> 70c/5.50ms via cross-CCD steal-lock contention while 0x294a400
        // MainSpin was already only 0.04 ms.
        constexpr int32_t max_draw_chunk_items = 14;
        constexpr int32_t max_splits_per_chunk = 12;
        constexpr int32_t max_steal_grain = 8;
        int32_t num_splits = 1;
        if (total_items > max_draw_chunk_items) {
            // Guard against exceeding the 512-slot GXContextStateShadowPool.
            bool pool_has_headroom = true;
            auto* gx_dev = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
            if (gx_dev != nullptr) {
                const int64_t active_idx = *reinterpret_cast<int32_t*>(gx_dev + 0x380);
                if (active_idx == 0 || active_idx == 1) {
                    auto* ctx_pool =
                        *reinterpret_cast<uint8_t**>(gx_dev + 0x350 + active_idx * 8);
                    if (ctx_pool != nullptr &&
                        __atomic_load_n(reinterpret_cast<const int32_t*>(ctx_pool + 0x28),
                                        __ATOMIC_RELAXED) >= 384) {
                        pool_has_headroom = false;
                    }
                }
            }
            if (pool_has_headroom) {
                num_splits = (total_items + max_draw_chunk_items - 1) / max_draw_chunk_items;
                if (num_splits > max_splits_per_chunk) {
                    num_splits = max_splits_per_chunk;
                }
            }
        }

        const auto compute_steal_grain = [orig_grain](int32_t len) noexcept -> int32_t {
            int32_t g = (orig_grain > 0 && orig_grain < len) ? orig_grain : len;
            if (g > max_steal_grain && len >= max_steal_grain * 2) {
                g = max_steal_grain;
            }
            return g;
        };

        int32_t cur = orig_start;
        if (num_splits > 1) {
            auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
            uint8_t* slots_base =
                (global_tp != nullptr) ? *reinterpret_cast<uint8_t**>(global_tp + 0x00)
                                       : nullptr;
            const int32_t base_len = total_items / num_splits;
            const int32_t rem = total_items - num_splits * base_len;
            for (int32_t s = 0; s < num_splits - 1 && slots_base != nullptr; ++s) {
                const int32_t chunk_len = base_len + ((rem > s) ? 1 : 0);
                const uint32_t w_idx = (s_rr_294a400++) % eff_workers;
                uint8_t* slot_ptr = slots_base + static_cast<size_t>(w_idx) * 0x60ULL;
                auto* sub_task =
                    static_cast<uint8_t*>(GXInternalTaskPool_AllocateTaskNode(slot_ptr));
                if (sub_task == nullptr) {
                    break;
                }
                const int32_t sub_end = cur + chunk_len;
                const int32_t sub_grain = compute_steal_grain(chunk_len);
                *reinterpret_cast<void**>(sub_task + 0x08) = cb;
                *reinterpret_cast<int32_t*>(sub_task + 0x10) = cur;
                *reinterpret_cast<int32_t*>(sub_task + 0x14) = sub_end;
                *reinterpret_cast<int32_t*>(sub_task + 0x18) = sub_grain;
                push_to_worker(w_idx, sub_task);
                cur = sub_end;
            }
        }

        // Push the remaining [cur, orig_end) range using the caller's original task node.
        const int32_t tail_len = orig_end - cur;
        const int32_t tail_grain = compute_steal_grain(tail_len);
        *reinterpret_cast<int32_t*>(t + 0x10) = cur;
        *reinterpret_cast<int32_t*>(t + 0x14) = orig_end;
        *reinterpret_cast<int32_t*>(t + 0x18) = tail_grain;
        const uint32_t tail_w = (s_rr_294a400++) % eff_workers;
        push_to_worker(tail_w, task);
        *reinterpret_cast<uint8_t*>(base + 0x31) = 1;
        return;
    }

    const uint32_t base_primary = GetBasePrimaryWorkerCap(worker_cnt);
    const uint32_t eff_cap =
        (IsTask294a400(task) && worker_cnt > 6u) ? worker_cnt : base_primary;
    const uint32_t safe_w =
        (eff_cap > 0u && worker_id >= eff_cap) ? (worker_id % eff_cap) : worker_id;
    push_to_worker(safe_w, task);

    if (*reinterpret_cast<uint8_t*>(base + 0x68) != 0 && safe_w == 0) {
        *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) = 1;
    }
    *reinterpret_cast<uint8_t*>(base + 0x31) = 1;
}

// ============================================================================
// [22] 0x21b89a0 (332 B) - GXWorkerTaskPool_WaitForIdleWorkers
// ============================================================================
void GXWorkerTaskPool_WaitForIdleWorkers(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    if (*reinterpret_cast<uint8_t*>(base + 0x68) == 0) {
        return;
    }
    auto* const ev = g_bb_gxpool_event;
    const uint64_t t_wait0 = ev ? __rdtsc() : 0ULL;

    uint32_t worker_count = *reinterpret_cast<uint32_t*>(base + 0x08);
    auto* idle_counter = reinterpret_cast<volatile int32_t*>(base + 0x18);

    if (worker_count != 0) {
        int32_t target_idle = static_cast<int32_t>(worker_count - 1);
        GxSpinState wait_spin{};
        while (target_idle > *idle_counter) {
            if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) != 0) {
                *reinterpret_cast<uint64_t*>(base + 0x10) = *reinterpret_cast<uint64_t*>(base + 0x70);
                const bool active_now = (*reinterpret_cast<uint8_t*>(base + 0x68) != 0);
                const uint32_t cur_idle = static_cast<uint32_t>(*idle_counter);
                uint32_t wake_cnt = 0u;
                uint32_t max_w_id = 6u;
                ComputeWakePlan(base, 0u, active_now, cur_idle, wake_cnt, max_w_id);
                if (!active_now) {
                    const uint32_t total_avail = *reinterpret_cast<uint32_t*>(base + 0x08) - 1u;
                    const uint32_t rem_idle = total_avail - wake_cnt;
                    _mm_mfence();
                    __atomic_exchange_n(reinterpret_cast<uint32_t*>(base + 0x18), rem_idle, __ATOMIC_SEQ_CST);
                } else if (wake_cnt != 0) {
                    __atomic_fetch_sub(reinterpret_cast<uint32_t*>(base + 0x18), wake_cnt, __ATOMIC_SEQ_CST);
                }

                uint32_t signaled = 0;
                if (wake_cnt != 0) {
                    void* wake_sem = *reinterpret_cast<void**>(base + 0x20);
                    g_gx_fast_wake.Signal(base, wake_sem, wake_cnt, false, max_w_id);
                    signaled = wake_cnt;
                }
                if (active_now) {
                    signaled += *reinterpret_cast<uint32_t*>(base + 0x34);
                }
                *reinterpret_cast<uint32_t*>(base + 0x34) = signaled;
                *reinterpret_cast<uint8_t*>(base + 0x31) = 0;
                *reinterpret_cast<uint8_t*>(base + 0x68) = 1;
                *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) = 0;

                if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c30ULL)) == 0) {
                    *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c32ULL)) = 1;
                    wait_spin.Finish(4u, static_cast<uint32_t>(*idle_counter));
                    if (ev) ev(3u, __rdtsc() - t_wait0, worker_count);
                    return;
                }
            }
            wait_spin.Step(4u);
        }
        wait_spin.Finish(4u, static_cast<uint32_t>(target_idle));

        uint32_t total_w = *reinterpret_cast<uint32_t*>(base + 0x08);
        if (total_w >= 2u) {
            auto* workers_base = *reinterpret_cast<uint8_t**>(base + 0x00);
            for (uint32_t idx = 1; idx < total_w; ++idx) {
                auto* state_ptr = reinterpret_cast<volatile uint32_t*>(
                    workers_base + static_cast<size_t>(idx) * 0x530ULL + 0x528ULL);
                GxSpinState state_spin{};
                while (*state_ptr != 2u) {
                    state_spin.Step(5u);
                }
                state_spin.Finish(5u, idx);
            }
        }
    }

    int32_t final_idle_read = *idle_counter;
    __asm__ volatile("" : : "r"(final_idle_read));
    *reinterpret_cast<uint8_t*>(base + 0x68) = 0;
    if (g_gx_294_batch_items > 0u) {
        g_gx_294_prev_items = g_gx_294_batch_items;
        g_gx_294_batch_items = 0u;
    }
    g_gx_batch_allow_extra.store(0u, std::memory_order_release);
    g_gx_pool_flush_epoch.fetch_add(1ULL, std::memory_order_relaxed);
    if (ev) ev(3u, __rdtsc() - t_wait0, worker_count);
}

// ============================================================================
// [23] 0x21b8710 (642 B) - GXWorkerTaskPool_FlushAndExecuteAllTasks
// ============================================================================
void GXWorkerTaskPool_FlushAndExecuteAllTasks(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    uint8_t active_flag = *reinterpret_cast<uint8_t*>(base + 0x68);
    if (*reinterpret_cast<uint8_t*>(base + 0x31) != 0) {
        if (active_flag == 0) {
            *reinterpret_cast<uint64_t*>(base + 0x10) = *reinterpret_cast<uint64_t*>(base + 0x70);
            const uint32_t total_avail = *reinterpret_cast<uint32_t*>(base + 0x08) - 1u;
            uint32_t wake_cnt = 0u;
            uint32_t max_w_id = 6u;
            ComputeWakePlan(base, 0u, false, total_avail, wake_cnt, max_w_id);
            const uint32_t rem_idle = total_avail - wake_cnt;
            _mm_mfence();
            __atomic_exchange_n(reinterpret_cast<uint32_t*>(base + 0x18), rem_idle, __ATOMIC_SEQ_CST);
            uint32_t signaled = 0;
            if (wake_cnt != 0) {
                void* wake_sem = *reinterpret_cast<void**>(base + 0x20);
                g_gx_fast_wake.Signal(base, wake_sem, wake_cnt, false, max_w_id);
                signaled = wake_cnt;
            }
            if (*reinterpret_cast<uint8_t*>(base + 0x68) != 0) {
                signaled += *reinterpret_cast<uint32_t*>(base + 0x34);
            }
            *reinterpret_cast<uint32_t*>(base + 0x34) = signaled;
            *reinterpret_cast<uint8_t*>(base + 0x31) = 0;
            *reinterpret_cast<uint8_t*>(base + 0x68) = 1;
        }
    } else if (active_flag == 0) {
        return;
    }

    *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c30ULL)) = 0;
    auto* idle_counter = reinterpret_cast<volatile int32_t*>(base + 0x18);

    auto wake_pending_workers = [&]() {
        *reinterpret_cast<uint64_t*>(base + 0x10) = *reinterpret_cast<uint64_t*>(base + 0x70);
        const bool active_now = (*reinterpret_cast<uint8_t*>(base + 0x68) != 0);
        const uint32_t cur_idle = static_cast<uint32_t>(*idle_counter);
        uint32_t wake_cnt = 0u;
        uint32_t max_w_id = 6u;
        ComputeWakePlan(base, 0u, active_now, cur_idle, wake_cnt, max_w_id);
        if (!active_now) {
            const uint32_t total_avail = *reinterpret_cast<uint32_t*>(base + 0x08) - 1u;
            const uint32_t rem_idle = total_avail - wake_cnt;
            _mm_mfence();
            __atomic_exchange_n(reinterpret_cast<uint32_t*>(base + 0x18), rem_idle, __ATOMIC_SEQ_CST);
        } else if (wake_cnt != 0) {
            __atomic_fetch_sub(reinterpret_cast<uint32_t*>(base + 0x18), wake_cnt, __ATOMIC_SEQ_CST);
        }
        uint32_t signaled = 0;
        if (wake_cnt != 0) {
            void* wake_sem = *reinterpret_cast<void**>(base + 0x20);
            g_gx_fast_wake.Signal(base, wake_sem, wake_cnt, false, max_w_id);
            signaled = wake_cnt;
        }
        if (active_now) {
            signaled += *reinterpret_cast<uint32_t*>(base + 0x34);
        }
        *reinterpret_cast<uint32_t*>(base + 0x34) = signaled;
        *reinterpret_cast<uint8_t*>(base + 0x31) = 0;
        *reinterpret_cast<uint8_t*>(base + 0x68) = 1;
        *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) = 0;
    };

    auto* const ev = g_bb_gxpool_event;
    if (ev) {
        ev(4u, 1ULL, *reinterpret_cast<uint32_t*>(base + 0x08));
    }
    uint64_t work_cyc = 0;
    uint64_t spin_cyc = 0;
    bool was_294_flush = false;
    bool did_spin_wait = false;

    auto any_worker_queued = [&]() noexcept -> bool {
        const uint32_t wc = *reinterpret_cast<uint32_t*>(base + 0x08);
        if (g_gx_fast_deques.HasAny(self, wc)) {
            return true;
        }
        auto* wb = *reinterpret_cast<uint8_t**>(base + 0x00);
        for (uint32_t idx = 0; idx < wc; ++idx) {
            if (*reinterpret_cast<const volatile uint64_t*>(
                    wb + static_cast<size_t>(idx) * 0x530ULL + 0x38ULL) != 0) {
                return true;
            }
        }
        return false;
    };

    for (;;) {
        const uint64_t tw0 = ev ? __rdtsc() : 0ULL;
        do {
            GXWorkerThreadContext_ExecuteOneTaskOrSteal(*reinterpret_cast<void**>(base + 0x00));
            if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) != 0) {
                wake_pending_workers();
            }
        } while (g_gx_fast_deques.Count(self, 0u) != 0u ||
                 *reinterpret_cast<uint64_t*>(*reinterpret_cast<uint8_t**>(base + 0x00) + 0x38) != 0 ||
                 any_worker_queued());
        if (ev) work_cyc += (__rdtsc() - tw0);

        *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c32ULL)) = 0;
        if (*reinterpret_cast<uint8_t*>(base + 0x68) == 0) {
            break;
        }

        uint32_t worker_count = *reinterpret_cast<uint32_t*>(base + 0x08);
        if (worker_count != 0) {
            const uint64_t ts0 = ev ? __rdtsc() : 0ULL;
            int32_t target_idle = static_cast<int32_t>(worker_count - 1u);
            bool restart_exec = false;
            GxSpinState idle_spin{};
            while (target_idle > *idle_counter) {
                did_spin_wait = true;
                if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c31ULL)) != 0) {
                    wake_pending_workers();
                    if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c30ULL)) == 0) {
                        *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c32ULL)) = 1;
                        restart_exec = true;
                        break;
                    }
                }
                if ((idle_spin.spins == 0u || (idle_spin.spins & 15u) == 0u) &&
                    any_worker_queued()) {
                    restart_exec = true;
                    break;
                }
                idle_spin.Step(6u);
            }
            idle_spin.Finish(6u, static_cast<uint32_t>(*idle_counter));
            if (restart_exec) {
                if (ev) spin_cyc += (__rdtsc() - ts0);
                continue;
            }

            uint32_t total_w = *reinterpret_cast<uint32_t*>(base + 0x08);
            if (total_w >= 2u) {
                auto* workers_base = *reinterpret_cast<uint8_t**>(base + 0x00);
                for (uint32_t idx = 1; idx < total_w; ++idx) {
                    auto* state_ptr = reinterpret_cast<volatile uint32_t*>(
                        workers_base + static_cast<size_t>(idx) * 0x530ULL + 0x528ULL);
                    GxSpinState state_spin{};
                    while (*state_ptr != 2u) {
                        did_spin_wait = true;
                        state_spin.Step(7u);
                    }
                    state_spin.Finish(7u, idx);
                }
            }
            if (ev) spin_cyc += (__rdtsc() - ts0);
        }

        int32_t final_idle_read = *idle_counter;
        __asm__ volatile("" : : "r"(final_idle_read));
        *reinterpret_cast<uint8_t*>(base + 0x68) = 0;
        if (g_gx_batch_allow_extra.load(std::memory_order_relaxed) != 0u ||
            g_gx_294_batch_items > 0u) {
            was_294_flush = true;
        }
        if (g_gx_294_batch_items > 0u) {
            g_gx_294_prev_items = g_gx_294_batch_items;
            g_gx_294_batch_items = 0u;
        }
        g_gx_batch_allow_extra.store(0u, std::memory_order_release);
        g_gx_pool_flush_epoch.fetch_add(1ULL, std::memory_order_relaxed);
        if (*reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c32ULL)) == 0) {
            break;
        }
    }

    if (ev) {
        if (work_cyc) ev(0u, work_cyc, 0u);
        if (spin_cyc) {
            ev(1u, spin_cyc, 0u);
            ev(was_294_flush ? 6u : 7u, spin_cyc, 0u);
            if (did_spin_wait) {
                const uint32_t last_w = g_gx_last_idle_worker.load(std::memory_order_relaxed);
                ev(last_w >= 6u ? 9u : 8u, 1ULL, 0u);
            }
        }
    }
    *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6c30ULL)) = 1;
}

// ============================================================================
// [24] 0x21b8670 (147 B) - GXWorkerTaskPool_WakeWorkers
// ============================================================================
void GXWorkerTaskPool_WakeWorkers(void* self, void* queue, uint32_t max_workers) {
    auto* base = static_cast<uint8_t*>(self);
    if (queue == nullptr) {
        queue = *reinterpret_cast<void**>(base + 0x70);
    }
    *reinterpret_cast<void**>(base + 0x10) = queue;

    const bool active_now = (*reinterpret_cast<uint8_t*>(base + 0x68) != 0);
    const uint32_t total_avail = *reinterpret_cast<uint32_t*>(base + 0x08) - 1u;
    const uint32_t cur_idle = *reinterpret_cast<uint32_t*>(base + 0x18);
    uint32_t wake_cnt = 0u;
    uint32_t max_w_id = 6u;
    ComputeWakePlan(base, max_workers, active_now, cur_idle, wake_cnt, max_w_id);

    if (!active_now) {
        g_gx_pool_flush_epoch.fetch_add(1ULL, std::memory_order_relaxed);
    }
    if (active_now) {
        if (wake_cnt != 0) {
            __atomic_fetch_sub(reinterpret_cast<uint32_t*>(base + 0x18), wake_cnt, __ATOMIC_SEQ_CST);
        }
    } else {
        uint32_t rem_idle = total_avail - wake_cnt;
        _mm_mfence();
        __atomic_exchange_n(reinterpret_cast<uint32_t*>(base + 0x18), rem_idle, __ATOMIC_SEQ_CST);
    }

    if (wake_cnt != 0) {
        void* wake_sem = *reinterpret_cast<void**>(base + 0x20);
        auto* const ev = g_bb_gxpool_event;
        const uint64_t t0 = ev ? __rdtsc() : 0ULL;
        g_gx_fast_wake.Signal(base, wake_sem, wake_cnt, false, max_w_id);
        if (ev) {
            ev(2u, __rdtsc() - t0, 0u);
            ev(5u, 1ULL, 0u);
        }
    }

    if (active_now) {
        wake_cnt += *reinterpret_cast<uint32_t*>(base + 0x34);
    }
    *reinterpret_cast<uint32_t*>(base + 0x34) = wake_cnt;
    *reinterpret_cast<uint8_t*>(base + 0x31) = 0;
    *reinterpret_cast<uint8_t*>(base + 0x68) = 1;
}

// ============================================================================
// [25] 0x21b84b0 (442 B) - GXWorkerTaskPool_ShutdownAndDestroy
// ============================================================================
void GXWorkerTaskPool_ShutdownAndDestroy(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    *reinterpret_cast<uint8_t*>(base + 0x30) = 1;

    uint32_t worker_count = *reinterpret_cast<uint32_t*>(base + 0x08);
    if (worker_count >= 2u) {
        int32_t expected_idle = static_cast<int32_t>(worker_count - 1u);
        auto* idle_ptr = reinterpret_cast<volatile int32_t*>(base + 0x18);
        GxSpinState sd_spin{};
        while (expected_idle > *idle_ptr) {
            sd_spin.Step(0u);
        }
        void* wake_sem = *reinterpret_cast<void**>(base + 0x20);
        g_gx_fast_wake.Signal(base, wake_sem, *reinterpret_cast<uint32_t*>(base + 0x08) - 1u, true);
    }

    auto* workers_base = *reinterpret_cast<uint8_t**>(base + 0x00);
    if (workers_base != nullptr) {
        if (*reinterpret_cast<uint32_t*>(base + 0x08) != 0) {
            uint32_t idx = 0;
            do {
                uint8_t* w_ctx = workers_base + static_cast<size_t>(idx) * 0x530ULL;
                if (*reinterpret_cast<uint64_t*>(w_ctx + 0x10) != 0) {
                    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a670ULL))(w_ctx + 0x80);
                    auto* thr = *reinterpret_cast<uint8_t**>(w_ctx + 0x10);
                    reinterpret_cast<void (*)(void*, uint32_t)>(GX_VMA(0x263b6a0ULL))(thr + 0x08, 0xFFFFFFFFu);
                    thr = *reinterpret_cast<uint8_t**>(w_ctx + 0x10);
                    if (thr != nullptr) {
                        void* owner_heap = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(thr);
                        auto* thr_vtbl = *reinterpret_cast<FnVoidPtr**>(thr);
                        thr_vtbl[1](thr);
                        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_heap);
                        h_vtbl[14](owner_heap, thr);
                        *reinterpret_cast<uint64_t*>(w_ctx + 0x10) = 0;
                    }
                }
                ++idx;
                workers_base = *reinterpret_cast<uint8_t**>(base + 0x00);
            } while (idx < *reinterpret_cast<uint32_t*>(base + 0x08));
        }

        if (workers_base != nullptr) {
            void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
            uint64_t array_count = *reinterpret_cast<uint64_t*>(workers_base - 0x08);
            for (uint64_t i = 0; i < array_count; ++i) {
                uint8_t* elem = workers_base + i * 0x530ULL;
                auto* e_vtbl = *reinterpret_cast<FnVoidPtr**>(elem);
                e_vtbl[1](elem);
            }
            auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
            h_vtbl[14](sys_heap, *reinterpret_cast<void**>(workers_base - 0x10));
            *reinterpret_cast<uint64_t*>(base + 0x00) = 0;
        }
    }

    void* wake_sem = *reinterpret_cast<void**>(base + 0x20);
    if (wake_sem != nullptr) {
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x263ac50ULL))(wake_sem);
        wake_sem = *reinterpret_cast<void**>(base + 0x20);
        if (wake_sem != nullptr) {
            void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
            auto* w_vtbl = *reinterpret_cast<FnVoidPtr**>(wake_sem);
            w_vtbl[0](wake_sem);
            auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
            h_vtbl[14](sys_heap, wake_sem);
            *reinterpret_cast<uint64_t*>(base + 0x20) = 0;
        }
    }

    void* listener = *reinterpret_cast<void**>(base + 0x38);
    if (listener != nullptr) {
        auto* l_vtbl = *reinterpret_cast<FnVoidPtrU32**>(listener);
        l_vtbl[2](listener, 0);
        listener = *reinterpret_cast<void**>(base + 0x38);
        if (listener != nullptr) {
            auto* l_vtbl2 = *reinterpret_cast<FnVoidPtr**>(listener);
            l_vtbl2[3](listener);
        }
    }

    void* def_queue = *reinterpret_cast<void**>(base + 0x70);
    if (def_queue != nullptr) {
        void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
        GXWorkStealingDeque_Dtor(def_queue);
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
        h_vtbl[14](sys_heap, def_queue);
        *reinterpret_cast<uint64_t*>(base + 0x70) = 0;
    }
    g_gx_fast_deques.Shutdown(self);
    g_gx_fast_wake.Shutdown(self);
}

// ============================================================================
// [26] 0x21b8140 (875 B) - GXWorkerTaskPool_Initialize
// ============================================================================
bool GXWorkerTaskPool_Initialize(void* self, const void* init_desc, const uint64_t* affinity_masks) {
    auto* base = static_cast<uint8_t*>(self);
    const auto* desc = static_cast<const uint8_t*>(init_desc);
    uint32_t worker_count = *reinterpret_cast<const uint32_t*>(desc + 0x00);
    const uint32_t base_w = GetBasePrimaryWorkerCap(worker_count);
    const uint32_t extra_w = (worker_count > 6u) ? (worker_count - 6u) : 0u;
    g_gx_adhoc_opt_counters.active_workers.store(base_w, std::memory_order_relaxed);
    g_gx_adhoc_opt_counters.extra_workers.store(extra_w, std::memory_order_relaxed);
    g_gx_batch_allow_extra.store(0u, std::memory_order_relaxed);
    g_gx_fast_deques.Init(self, worker_count);
    g_gx_fast_wake.Init(self, worker_count);

    *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
    *reinterpret_cast<uint32_t*>(base + 0x18) = 0;

    auto** sys_heap_slot = reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
    void* sys_heap = *sys_heap_slot;
    void* wake_sem = nullptr;
    {
        auto* h_vtbl = *reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap);
        void* raw_sem = h_vtbl[11](sys_heap, 0x20ULL, 0x08ULL);
        if (raw_sem != nullptr) {
            reinterpret_cast<void (*)(void*, uint32_t, uint32_t)>(GX_VMA(0x263aad0ULL))(
                raw_sem, 0, worker_count - 1u);
            wake_sem = raw_sem;
        }
    }
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x263acc0ULL))(wake_sem);
    *reinterpret_cast<void**>(base + 0x20) = wake_sem;
    *reinterpret_cast<uint8_t*>(base + 0x30) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x28) = 0;
    *reinterpret_cast<uint8_t*>(base + 0x31) = 0;

    sys_heap = *sys_heap_slot;
    uint8_t* workers_array = nullptr;
    {
        auto* h_vtbl = *reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap);
        size_t alloc_bytes = static_cast<size_t>(worker_count) * 0x530ULL + 0x10ULL;
        auto* raw_block = static_cast<uint8_t*>(h_vtbl[11](sys_heap, alloc_bytes, 0x10ULL));
        if (raw_block != nullptr) {
            for (uint32_t i = 0; i < worker_count; ++i) {
                uint8_t* elem = raw_block + 0x10ULL + static_cast<size_t>(i) * 0x530ULL;
                *reinterpret_cast<uint64_t*>(elem + 0x00) = GX_VMA(0x535fc20ULL);
                *reinterpret_cast<uint64_t*>(elem + 0x10) = 0;
                *reinterpret_cast<uint64_t*>(elem + 0x08) = 0;
                reinterpret_cast<FnVoidPtr>(GX_VMA(0xe47a50ULL))(elem + 0x18);

                uint8_t* sync_prim = elem + 0x80;
                reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a510ULL))(sync_prim);
                *reinterpret_cast<uint64_t*>(sync_prim) = GX_VMA(0x53b6c40ULL);
                reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a610ULL))(sync_prim);

                *reinterpret_cast<uint32_t*>(elem + 0xa0) = 0;
                *reinterpret_cast<uint64_t*>(elem + 0xa8) = 0;
                *reinterpret_cast<uint64_t*>(elem + 0xc8) = GX_VMA(0x53b5110ULL);
                std::memset(elem + 0xd0, 0, 0x448);
                *reinterpret_cast<uint64_t*>(elem + 0x518) = GX_VMA(0x52b5dd0ULL);
                *reinterpret_cast<uint64_t*>(elem + 0xb0) = 0;
                *reinterpret_cast<uint32_t*>(elem + 0xb8) =
                    reinterpret_cast< uint32_t (*)() >(GX_VMA(0x207b9f0ULL))();
                *reinterpret_cast<uint64_t*>(elem + 0xc0) = 0;
                *reinterpret_cast<uint32_t*>(elem + 0x520) = 0;
                *reinterpret_cast<void**>(elem + 0xd0) = elem + 0xb0;
                *reinterpret_cast<uint32_t*>(elem + 0x528) = 0;
            }
            *reinterpret_cast<uint64_t*>(raw_block + 0x08) = worker_count;
            *reinterpret_cast<void**>(raw_block + 0x00) = raw_block;
            workers_array = raw_block + 0x10ULL;
        }
    }

    *reinterpret_cast<uint8_t**>(base + 0x00) = workers_array;
    *reinterpret_cast<uint32_t*>(base + 0x08) = worker_count;

    void* listener = *reinterpret_cast<void* const*>(desc + 0x08);
    *reinterpret_cast<void**>(base + 0x38) = listener;
    if (listener != nullptr) {
        auto* l_vtbl = *reinterpret_cast<FnVoidPtrU32**>(listener);
        l_vtbl[0](listener, worker_count);
        listener = *reinterpret_cast<void* const*>(desc + 0x08);
        if (listener != nullptr) {
            auto* l_vtbl2 = *reinterpret_cast<FnVoidPtrU32**>(listener);
            l_vtbl2[1](listener, 0);
        }
    }

    GXWorkerThreadContext_InitializeMasterWorker(*reinterpret_cast<void**>(base + 0x00), self);

    if (worker_count >= 2u) {
        if (affinity_masks != nullptr) {
            for (uint32_t idx = 0; idx < worker_count - 1u; ++idx) {
                uint32_t stack_sz = *reinterpret_cast<const uint32_t*>(desc + 0x04);
                // `GXDevice + 0x1f0` only stores 5 PS4 affinity entries (`idx = 0..4`);
                // extra PC workers (`idx >= 5`) default to unrestricted mask and are pinned by `bbport_threads.h`.
                uint64_t mask = (idx < 5u) ? affinity_masks[idx] : 0xFFFFFFFFULL;
                uint32_t w_id = idx + 1u;
                uint8_t* w_ctx = *reinterpret_cast<uint8_t**>(base + 0x00) + static_cast<size_t>(w_id) * 0x530ULL;
                GXWorkerThreadContext_InitializeAndSpawnWorker(w_ctx, self, stack_sz, w_id, mask);
            }
        } else {
            for (uint32_t w_id = 1u; w_id < worker_count; ++w_id) {
                uint32_t stack_sz = *reinterpret_cast<const uint32_t*>(desc + 0x04);
                uint8_t* w_ctx = *reinterpret_cast<uint8_t**>(base + 0x00) + static_cast<size_t>(w_id) * 0x530ULL;
                GXWorkerThreadContext_InitializeAndSpawnWorker(w_ctx, self, stack_sz, w_id, 0xFFFFFFFFULL);
            }
        }
    }

    int32_t expected_idle = static_cast<int32_t>(*reinterpret_cast<uint32_t*>(base + 0x08) - 1u);
    auto* idle_ptr = reinterpret_cast<volatile int32_t*>(base + 0x18);
    GxSpinState init_spin{};
    while (expected_idle > *idle_ptr) {
        init_spin.Step(0u);
    }

    if (*reinterpret_cast<uint32_t*>(base + 0x08) >= 2u) {
        for (uint32_t w_id = 1u; w_id < *reinterpret_cast<uint32_t*>(base + 0x08); ++w_id) {
            uint8_t* w_ctx = *reinterpret_cast<uint8_t**>(base + 0x00) + static_cast<size_t>(w_id) * 0x530ULL;
            reinterpret_cast<FnVoidPtr>(GX_VMA(0x263a670ULL))(w_ctx + 0x80);
        }
    }

    sys_heap = *sys_heap_slot;
    void* def_queue = nullptr;
    {
        auto* h_vtbl = *reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap);
        void* raw_q = h_vtbl[11](sys_heap, 0x68ULL, 0x08ULL);
        if (raw_q != nullptr) {
            reinterpret_cast<FnVoidPtr>(GX_VMA(0xe47a50ULL))(raw_q);
            def_queue = raw_q;
        }
    }
    *reinterpret_cast<void**>(base + 0x70) = def_queue;
    *reinterpret_cast<uint8_t*>(base + 0x68) = 0;
    return true;
}

// ============================================================================
// [27] 0x21b8050 (233 B) - GXWorkerTaskPool_Ctor
// ============================================================================
void GXWorkerTaskPool_Ctor(void* self) {
    auto* base = static_cast<uint8_t*>(self);
    auto** heap_slot = reinterpret_cast<void**>(GX_VMA(0x5540670ULL));
    void* heap = *heap_slot;
    if (heap == nullptr) {
        heap = reinterpret_cast<FnPtrVoid>(GX_VMA(0x2ba2b10ULL))();
        *heap_slot = heap;
    }

    uint64_t heap_caps = 0;
    {
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*, uint32_t)>(heap);
        h_vtbl[4](&heap_caps, heap, 0);
    }
    if ((heap_caps & 0x20ULL) == 0) {
        reinterpret_cast<void (*)(uint32_t, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
            0, 0x3e, reinterpret_cast<const char*>(GX_VMA(0x4737dc0ULL)));
    }

    *reinterpret_cast<uint64_t*>(base + 0x58) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x50) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x48) = 0;
    *reinterpret_cast<void**>(base + 0x60) = heap;
    *reinterpret_cast<uint8_t*>(base + 0x68) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x70) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x38) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x30) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x28) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x20) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x18) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x08) = 0;
    *reinterpret_cast<uint64_t*>(base + 0x00) = 0;
}

// ============================================================================
// [28] 0x21b7f60 (233 B) - GXInternalTaskPool_AllocateTaskNode
// ============================================================================
void* GXInternalTaskPool_AllocateTaskNode(void* pool_slot) {
    auto* base = static_cast<uint8_t*>(pool_slot);
    if (__atomic_load_n(reinterpret_cast<uint8_t* const*>(base + 0x38), __ATOMIC_ACQUIRE) != nullptr) {
        auto* node = __atomic_exchange_n(
            reinterpret_cast<uint8_t**>(base + 0x38), nullptr, __ATOMIC_ACQ_REL);
        int32_t write_idx = *reinterpret_cast<int32_t*>(base + 0x14);
        int32_t cap = *reinterpret_cast<int32_t*>(base + 0x18);
        auto* ring = *reinterpret_cast<uint8_t***>(base + 0x00);

        while (node != nullptr) {
            auto* next_node = *reinterpret_cast<uint8_t**>(node + 0x20);
            int32_t next_idx = write_idx + 1;
            int32_t wrap_sub = (next_idx < cap) ? 0 : cap;
            ring[write_idx] = node;
            write_idx = write_idx - wrap_sub + 1;
            node = next_node;
        }

        *reinterpret_cast<int32_t*>(base + 0x14) = write_idx;
        const uint32_t drained = __atomic_exchange_n(
            reinterpret_cast<uint32_t*>(base + 0x54), 0u, __ATOMIC_RELAXED);
        *reinterpret_cast<uint32_t*>(base + 0x58) += drained;
    }

    int32_t read_idx = *reinterpret_cast<int32_t*>(base + 0x10);
    int32_t cap = *reinterpret_cast<int32_t*>(base + 0x18);
    auto* ring = *reinterpret_cast<uint8_t***>(base + 0x00);
    if (read_idx == *reinterpret_cast<int32_t*>(base + 0x14) || ring == nullptr) {
        return nullptr;
    }
    uint8_t* allocated = ring[read_idx];
    if (allocated == nullptr) {
        return nullptr;
    }
    int32_t next_read = read_idx + 1;
    *reinterpret_cast<int32_t*>(base + 0x10) = next_read;

    int32_t wrapped_read = next_read - cap;
    if (wrapped_read >= 0) {
        *reinterpret_cast<int32_t*>(base + 0x10) = wrapped_read;
        next_read = wrapped_read;
    }

    *reinterpret_cast<uint32_t*>(allocated + 0x20) = *reinterpret_cast<uint32_t*>(base + 0x40);

    int32_t used = next_read - *reinterpret_cast<int32_t*>(base + 0x14);
    if (used < 0) {
        used += cap;
    }
    int32_t cur_max = *reinterpret_cast<int32_t*>(base + 0x50);
    if (cur_max <= used) {
        *reinterpret_cast<int32_t*>(base + 0x50) = used;
    }

    return allocated;
}

static inline bool GxRqGuidedEnabled() noexcept {
    // Opt-in only (`BB_RQ_GUIDED=1`): in `bb_vulkan`, each extra `0x294a400` sub-chunk
    // allocates a fresh GX TLSF command context and adds Stage A/B task state resets; on 6-core
    // CPUs aggressive guided splitting inflated `0x294a400` from 48c/3.70 ms -> 88c/4.89 ms
    // and Stage A/B from 3.3 ms -> 5.4-6.1 ms with zero `MainSpin` reduction (0.05 -> 0.05 ms).
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_RqGuided) != 0u;
}

// ============================================================================
// [29] 0x21b7e10 (336 B) - GXParallelForTask_SplitAndDispatch
// ============================================================================
bool GXParallelForTask_SplitAndDispatch(void* self, void* worker_pool) {
    auto* task = static_cast<uint8_t*>(self);
    auto* pool = static_cast<uint8_t*>(worker_pool);

    int32_t cur_start = *reinterpret_cast<int32_t*>(task + 0x10);
    int32_t cur_end = *reinterpret_cast<int32_t*>(task + 0x14);
    int32_t grain = *reinterpret_cast<int32_t*>(task + 0x18);
    if (grain <= 0) {
        grain = 1;
    }

    int32_t total_items = cur_end - cur_start;
    int32_t raw_worker_cnt = *reinterpret_cast<int32_t*>(pool + 0x08);
    // Only verified `0x294a400` tasks may be routed to extra PC workers (`worker_id >= 6`);
    // legacy callbacks (e.g. `0x225bdd0` with fixed 6-slot arrays) stay strictly on `0..5`.
    const bool allow_extra_task = IsTask294a400(task);
    const bool is_sfx_draw_23054f0 = !allow_extra_task && IsTask23054f0(task);
    const bool guided_task = allow_extra_task && GxRqGuidedEnabled() && (grain < total_items);
    // `0x23054f0` (SFX particle draw prep) has zero per-chunk setup overhead yet PS4 ships with
    // `grain = 16` (`10c/161i` in Hunter's Dream -> 1 heavy fog/petal chunk stalls `MainSpin oth`
    // for ~0.12 ms while `t0 = 0.01 ms`). Grain `4` + 4x splits balances all 6 CCD-0 cores cleanly
    // without excessive deque chunk churn on heavy bonfire frames (`~342i`).
    if (is_sfx_draw_23054f0 && grain > 4 && total_items >= 16) {
        grain = 4;
    }
    int32_t max_chunks = total_items / grain;
    const int32_t base_primary =
        static_cast<int32_t>(GetBasePrimaryWorkerCap(static_cast<uint32_t>(raw_worker_cnt)));
    int32_t worker_cnt =
        (allow_extra_task && raw_worker_cnt > 6) ? raw_worker_cnt : base_primary;
    if (allow_extra_task && raw_worker_cnt > 6 && *reinterpret_cast<uint8_t*>(pool + 0x68) == 0) {
        g_gx_batch_allow_extra.store(1u, std::memory_order_release);
    }
    int32_t target_splits = worker_cnt;
    if (is_sfx_draw_23054f0 && worker_cnt > 1 && total_items >= worker_cnt * 4) {
        target_splits = worker_cnt * 4;
    } else if (worker_cnt > 1 && total_items >= worker_cnt * 4) {
        // When guided late splitting is opted in on `0x294a400`, emit 1 chunk per worker initially
        // and let `TrySplitGrain`/`TrySplitHalf` carve only large stragglers (>= 20 items).
        target_splits = guided_task ? worker_cnt : (worker_cnt * 3);
    }
    int32_t num_splits = (max_chunks > target_splits) ? target_splits : max_chunks;

    if (num_splits > 0 && worker_cnt > 0) {
        int32_t base_items_per_split = total_items / num_splits;
        int32_t remainder = total_items - num_splits * base_items_per_split;
        uint8_t* prev_task = task;

        for (int32_t idx = 0; idx < num_splits; ++idx) {
            int32_t chunk_len = base_items_per_split + ((remainder > idx) ? 1 : 0);
            const int32_t w_idx = idx % worker_cnt;
            uint8_t* sub_task = nullptr;

            int32_t sub_grain = (chunk_len > grain) ? grain : chunk_len;

            if (idx > 0) {
                auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
                void* cb = *reinterpret_cast<void**>(task + 0x08);
                int32_t sub_end = cur_start + chunk_len;
                uint8_t* slot_ptr = *reinterpret_cast<uint8_t**>(global_tp + 0x00) +
                                    static_cast<size_t>(w_idx) * 0x60ULL;
                sub_task = static_cast<uint8_t*>(GXInternalTaskPool_AllocateTaskNode(slot_ptr));
                if (sub_task == nullptr) {
                    // Pool exhausted: extend the previous chunk to cover remaining items with zero overlap.
                    *reinterpret_cast<int32_t*>(prev_task + 0x14) = cur_end;
                    break;
                }
                *reinterpret_cast<void**>(sub_task + 0x08) = cb;
                *reinterpret_cast<int32_t*>(sub_task + 0x10) = cur_start;
                *reinterpret_cast<int32_t*>(sub_task + 0x14) = sub_end;
                *reinterpret_cast<int32_t*>(sub_task + 0x18) = sub_grain;
            } else {
                int32_t sub_end = cur_start + chunk_len;
                *reinterpret_cast<int32_t*>(task + 0x10) = cur_start;
                *reinterpret_cast<int32_t*>(task + 0x14) = sub_end;
                *reinterpret_cast<int32_t*>(task + 0x18) = sub_grain;
                sub_task = task;
            }

            if (!g_gx_fast_deques.Push(worker_pool, static_cast<uint32_t>(w_idx), sub_task)) {
                auto* workers_base = *reinterpret_cast<uint8_t**>(pool + 0x00);
                uint8_t* target_deque =
                    workers_base + static_cast<size_t>(w_idx) * 0x530ULL + 0x18ULL;
                reinterpret_cast<void (*)(void*, void*)>(GX_VMA(0xe47ab0ULL))(target_deque, sub_task);
            }

            prev_task = sub_task;
            cur_start += chunk_len;
        }
    }

    return true;
}

// ============================================================================
// [30] 0x21b7d40 (204 B) - GXParallelForTask_TrySplitHalf
// ============================================================================
bool GXParallelForTask_TrySplitHalf(void* self, void** out_split_task) {
    auto* task = static_cast<uint8_t*>(self);
    int32_t start = *reinterpret_cast<int32_t*>(task + 0x10);
    int32_t end = *reinterpret_cast<int32_t*>(task + 0x14);
    int32_t span = end - start;
    if (span == 0) {
        return false;
    }

    int32_t grain = *reinterpret_cast<int32_t*>(task + 0x18);
    const bool guided = GxRqGuidedEnabled() && IsTask294a400(task) && (grain < span);
    const int32_t min_split_grain = guided ? ((grain < 10) ? grain : 10) : grain;
    if (span < min_split_grain * 2) {
        return false;
    }

    int32_t sum = start + end;
    int32_t mid = (sum + static_cast<int32_t>(static_cast<uint32_t>(sum) >> 31)) >> 1;

    uint8_t* fs_base = gx_read_fs_base();
    auto* cur_worker = *reinterpret_cast<uint8_t**>(fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL)));
    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    void* cb = *reinterpret_cast<void**>(task + 0x08);

    int32_t upper_span = end - mid;
    int32_t sub_grain = (upper_span > grain) ? grain : upper_span;
    uint32_t worker_id = *reinterpret_cast<uint32_t*>(cur_worker + 0xa0);
    uint8_t* slot_ptr = *reinterpret_cast<uint8_t**>(global_tp + 0x00) + static_cast<size_t>(worker_id) * 0x60ULL;

    auto* new_task = static_cast<uint8_t*>(GXInternalTaskPool_AllocateTaskNode(slot_ptr));
    if (new_task == nullptr) {
        return false;
    }
    *reinterpret_cast<void**>(new_task + 0x08) = cb;
    *reinterpret_cast<int32_t*>(new_task + 0x10) = mid;
    *reinterpret_cast<int32_t*>(new_task + 0x14) = end;
    *reinterpret_cast<int32_t*>(new_task + 0x18) = sub_grain;

    *reinterpret_cast<int32_t*>(task + 0x14) = mid;
    *out_split_task = new_task;
    return true;
}

// ============================================================================
// [31] 0x21b7c90 (172 B) - GXParallelForTask_TrySplitGrain
// ============================================================================
bool GXParallelForTask_TrySplitGrain(void* self, void** out_split_task) {
    auto* task = static_cast<uint8_t*>(self);
    *out_split_task = nullptr;

    int32_t start = *reinterpret_cast<int32_t*>(task + 0x10);
    int32_t end = *reinterpret_cast<int32_t*>(task + 0x14);
    int32_t span = end - start;
    if (span == 0) {
        return false;
    }

    int32_t grain = *reinterpret_cast<int32_t*>(task + 0x18);
    const bool guided = GxRqGuidedEnabled() && IsTask294a400(task) && (grain < span);
    int32_t take = grain;
    if (guided) {
        // Guided self-scheduling (K=3, M=10): pop ceil(span/3) clamped to [min(grain, 10), grain]
        // so opt-in guided splitting never chops chunks below FromSoft's 10-item TLSF floor.
        take = (span + 2) / 3;
        const int32_t floor_m = (grain < 10) ? grain : 10;
        if (take > grain) {
            take = grain;
        }
        if (take < floor_m) {
            take = floor_m;
        }
    }
    if (span < take * 2) {
        return false;
    }

    int32_t split_pt = start + take;
    uint8_t* fs_base = gx_read_fs_base();
    auto* cur_worker = *reinterpret_cast<uint8_t**>(fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e4658ULL)));
    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    void* cb = *reinterpret_cast<void**>(task + 0x08);

    uint32_t worker_id = *reinterpret_cast<uint32_t*>(cur_worker + 0xa0);
    uint8_t* slot_ptr = *reinterpret_cast<uint8_t**>(global_tp + 0x00) + static_cast<size_t>(worker_id) * 0x60ULL;

    auto* new_task = static_cast<uint8_t*>(GXInternalTaskPool_AllocateTaskNode(slot_ptr));
    if (new_task == nullptr) {
        return false;
    }
    *reinterpret_cast<void**>(new_task + 0x08) = cb;
    *reinterpret_cast<int32_t*>(new_task + 0x10) = start;
    *reinterpret_cast<int32_t*>(new_task + 0x14) = split_pt;
    *reinterpret_cast<int32_t*>(new_task + 0x18) = take;

    *reinterpret_cast<int32_t*>(task + 0x10) = split_pt;
    *out_split_task = new_task;
    return true;
}

// ============================================================================
// [32] 0x21b7be0 (166 B) - GXParallelForTask_ExecuteAndRecycle
// ============================================================================
void GXParallelForTask_ExecuteAndRecycle(void* self, uint32_t worker_id) {
    auto* task = static_cast<uint8_t*>(self);
    void* cb = *reinterpret_cast<void**>(task + 0x08);
    {
        auto* cb_vtbl = *reinterpret_cast<void (***)(void*, void*, uint32_t)>(cb);
        auto* const rec = g_bb_gxpool_partask;
        const int32_t s = *reinterpret_cast<const int32_t*>(task + 0x10);
        const int32_t e = *reinterpret_cast<const int32_t*>(task + 0x14);
        const uint32_t items = (e > s) ? static_cast<uint32_t>(e - s) : 0u;
        const uint64_t t0 = rec ? __rdtsc() : 0ULL;
        const void* fn_ptr = reinterpret_cast<const void*>(cb_vtbl[2]);
        if (fn_ptr == reinterpret_cast<const void*>(GX_VMA(0x294a400ULL)) &&
            gx_adhoc_opt::Tlsf294Enabled()) [[likely]] {
            ExecuteParTask294a400Tlsf(cb, reinterpret_cast<const int32_t*>(task + 0x10), worker_id);
        } else if (fn_ptr == reinterpret_cast<const void*>(GX_VMA(0x225bdd0ULL)) &&
                   gx_adhoc_opt::RbTreeLinearEnabled()) {
            ExecuteParTask225bdd0Linear(cb, reinterpret_cast<const int32_t*>(task + 0x10), worker_id);
        } else {
            cb_vtbl[2](cb, task + 0x10, worker_id);
        }
        if (rec) {
            rec(reinterpret_cast<uint64_t>(cb_vtbl[2]), __rdtsc() - t0, worker_id, items);
        }
    }

    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    uint32_t owner_pool_id = *reinterpret_cast<uint32_t*>(task + 0x20);
    uint8_t* slots_base = *reinterpret_cast<uint8_t**>(global_tp + 0x00);
    uint8_t* slot = slots_base + static_cast<size_t>(owner_pool_id) * 0x60ULL;

    if (*reinterpret_cast<uint32_t*>(slot + 0x40) == worker_id) {
        int32_t write_idx = *reinterpret_cast<int32_t*>(slot + 0x14);
        int32_t next_idx = write_idx + 1;
        *reinterpret_cast<int32_t*>(slot + 0x14) = next_idx;
        auto* ring = *reinterpret_cast<void***>(slot + 0x00);
        ring[write_idx] = task;
        int32_t wrapped = next_idx - *reinterpret_cast<int32_t*>(slot + 0x18);
        if (wrapped >= 0) {
            *reinterpret_cast<int32_t*>(slot + 0x14) = wrapped;
        }
        return;
    }

    auto* head_ptr = reinterpret_cast<uint8_t**>(slot + 0x38);
    uint8_t* old_head = __atomic_load_n(head_ptr, __ATOMIC_RELAXED);
    do {
        *reinterpret_cast<uint8_t**>(task + 0x20) = old_head;
    } while (!__atomic_compare_exchange_n(
        head_ptr, &old_head, task, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    __atomic_fetch_add(reinterpret_cast<uint32_t*>(slot + 0x54), 1u, __ATOMIC_RELAXED);
}

// ============================================================================
// [33] 0x21b7490 (1724 B) - GXInternalTaskPool_RegisterDebugProperties
// ============================================================================
void GXInternalTaskPool_RegisterDebugProperties(void* prop_bag) {
    auto* bag = static_cast<uint8_t*>(prop_bag);
    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    if (global_tp == nullptr) {
        return;
    }

    struct PropGroupDesc {
        uint64_t    pad0;
        const void* name_utf16;
    } group_desc{0, reinterpret_cast<const void*>(GX_VMA(0x49c36d0ULL))}; // u"InternalTaskPool"

    void* group_res = reinterpret_cast<void* (*)(void*, void*, uint32_t)>(GX_VMA(0x236c900ULL))(
        bag, &group_desc, 0);
    group_desc.name_utf16 = nullptr;
    if (group_res == nullptr) {
        return;
    }

    auto release_ref_str = [](uint8_t* str_obj) {
        if (str_obj == nullptr) {
            return;
        }
        uint32_t rc = *reinterpret_cast<uint32_t*>(str_obj + 0x38) - 1u;
        *reinterpret_cast<uint32_t*>(str_obj + 0x38) = rc;
        if (rc == 0) {
            void* str_heap = *reinterpret_cast<void**>(GX_VMA(0x5540e10ULL));
            if (*reinterpret_cast<uint64_t*>(str_obj + 0x20) >= 8ULL) {
                void* buf_alloc = *reinterpret_cast<void**>(str_obj + 0x28);
                auto* ba_vtbl = *reinterpret_cast<void (***)(void*, void*)>(buf_alloc);
                ba_vtbl[14](buf_alloc, *reinterpret_cast<void**>(str_obj + 0x08));
            }
            *reinterpret_cast<uint64_t*>(str_obj + 0x20) = 7ULL;
            *reinterpret_cast<uint64_t*>(str_obj + 0x18) = 0ULL;
            *reinterpret_cast<uint16_t*>(str_obj + 0x08) = 0;
            auto* sh_vtbl = *reinterpret_cast<void (***)(void*, void*)>(str_heap);
            sh_vtbl[14](str_heap, str_obj);
        }
    };

    auto register_pool_metric = [&](uint32_t pool_idx, uintptr_t fmt_addr, size_t field_off) {
        struct FormattedProp {
            uint8_t* str_obj;
            uint64_t raw_str;
        } fmt_prop{nullptr, 0};

        reinterpret_cast<void (*)(void*, const void*, uint32_t)>(GX_VMA(0x2ba7d40ULL))(
            &fmt_prop, reinterpret_cast<const void*>(fmt_addr), pool_idx);

        uint8_t* retained_obj = nullptr;
        uint64_t active_raw = fmt_prop.raw_str;
        if (active_raw == 0 && fmt_prop.str_obj != nullptr) {
            *reinterpret_cast<uint32_t*>(fmt_prop.str_obj + 0x38) += 1u;
            retained_obj = fmt_prop.str_obj;
        }

        uint8_t* slot_base = *reinterpret_cast<uint8_t**>(global_tp + 0x00) +
                             static_cast<size_t>(pool_idx) * 0x60ULL;
        void* metric_ptr = slot_base + field_off;

        FormattedProp bind_arg{nullptr, 0};
        if (active_raw == 0) {
            if (retained_obj != nullptr) {
                bind_arg.str_obj = retained_obj;
                *reinterpret_cast<uint32_t*>(retained_obj + 0x38) += 1u;
                reinterpret_cast<void (*)(void*, void*, void*)>(GX_VMA(0x29055d0ULL))(bag, &bind_arg, metric_ptr);
                bind_arg.raw_str = 0;
                release_ref_str(retained_obj);
                bind_arg.str_obj = nullptr;
            } else {
                reinterpret_cast<void (*)(void*, void*, void*)>(GX_VMA(0x29055d0ULL))(bag, &bind_arg, metric_ptr);
                bind_arg.raw_str = 0;
            }
        } else {
            bind_arg.raw_str = active_raw;
            reinterpret_cast<void (*)(void*, void*, void*)>(GX_VMA(0x29055d0ULL))(bag, &bind_arg, metric_ptr);
            bind_arg.raw_str = 0;
        }

        release_ref_str(retained_obj);
        fmt_prop.raw_str = 0;
        release_ref_str(fmt_prop.str_obj);
        fmt_prop.str_obj = nullptr;
    };

    uint32_t count = *reinterpret_cast<uint32_t*>(global_tp + 0x08);
    if (count != 0) {
        for (uint32_t i = 0; i < count; ++i) {
            register_pool_metric(i, GX_VMA(0x49c36f2ULL), 0x44ULL); // u"pool%d cur"
            count = *reinterpret_cast<uint32_t*>(global_tp + 0x08);
        }
        if (count != 0) {
            for (uint32_t i = 0; i < count; ++i) {
                register_pool_metric(i, GX_VMA(0x49c3708ULL), 0x48ULL); // u"pool%d max"
                count = *reinterpret_cast<uint32_t*>(global_tp + 0x08);
            }
            if (count != 0) {
                for (uint32_t i = 0; i < count; ++i) {
                    register_pool_metric(i, GX_VMA(0x49c371eULL), 0x4cULL); // u"pool%d free"
                }
            }
        }
    }

    auto* stack_begin = *reinterpret_cast<uint8_t***>(bag + 0x08);
    auto* stack_top = *reinterpret_cast<uint8_t***>(bag + 0x10);
    if (stack_begin != stack_top) {
        uint8_t* node = *(stack_top - 1);
        if (node != nullptr) {
            uint32_t rc_word = *reinterpret_cast<uint32_t*>(node + 0x08);
            uint32_t new_low = (rc_word + 0x7fffu) & 0x7fffu;
            uint32_t updated = (rc_word & 0xffff8000u) | new_low;
            *reinterpret_cast<uint32_t*>(node + 0x08) = updated;
            if (new_low == 0 && (rc_word & 0x40000000u) != 0) {
                auto* n_vtbl = *reinterpret_cast<FnVoidPtr**>(node);
                n_vtbl[3](node);
                updated = *reinterpret_cast<uint32_t*>(node + 0x08) & 0xbfffffffu;
                *reinterpret_cast<uint32_t*>(node + 0x08) = updated;
            }
            uint32_t weak_cnt = ((updated >> 15) + 0x7fffu) & 0x7fffu;
            uint32_t final_word = (updated & 0xc0007fffu) | (weak_cnt << 15);
            *reinterpret_cast<uint32_t*>(node + 0x08) = final_word;
            if (weak_cnt == 0) {
                *reinterpret_cast<uint32_t*>(node + 0x08) = updated | 0x3fff8000u;
                auto* n_vtbl = *reinterpret_cast<FnVoidPtr**>(node);
                n_vtbl[4](node);
            }
            *(stack_top - 1) = nullptr;
            stack_top = *reinterpret_cast<uint8_t***>(bag + 0x10);
        }
        *reinterpret_cast<uint8_t***>(bag + 0x10) = stack_top - 1;
    }
}

// ============================================================================
// [34] 0x21b7440 (76 B) - GXInternalTaskPool_UpdateTelemetryCounters
// ============================================================================
void GXInternalTaskPool_UpdateTelemetryCounters() {
    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    if (global_tp == nullptr) {
        return;
    }
    uint32_t count = *reinterpret_cast<uint32_t*>(global_tp + 0x08);
    if (count == 0) {
        return;
    }
    uint8_t* slot_ptr = *reinterpret_cast<uint8_t**>(global_tp + 0x00) + 0x58ULL;
    for (uint32_t i = 0; i < count; ++i) {
        int32_t cur_peak = *reinterpret_cast<int32_t*>(slot_ptr - 0x08);
        *reinterpret_cast<int32_t*>(slot_ptr - 0x14) = cur_peak;
        int32_t all_time_max = *reinterpret_cast<int32_t*>(slot_ptr - 0x10);
        if (cur_peak >= all_time_max) {
            all_time_max = cur_peak;
        }
        *reinterpret_cast<int32_t*>(slot_ptr - 0x10) = all_time_max;
        int32_t freed_cnt = *reinterpret_cast<int32_t*>(slot_ptr + 0x00);
        *reinterpret_cast<int32_t*>(slot_ptr - 0x0c) = freed_cnt;
        *reinterpret_cast<int32_t*>(slot_ptr - 0x08) = 0;
        *reinterpret_cast<int32_t*>(slot_ptr + 0x00) = 0;
        slot_ptr += 0x60ULL;
    }
}

// ============================================================================
// [35] 0x21b73e0 (82 B) - GXInternalTaskPool_ShutdownGlobal
// ============================================================================
void GXInternalTaskPool_ShutdownGlobal() {
    void* global_tp = *reinterpret_cast<void**>(GX_VMA(0x56a6c28ULL));
    if (global_tp != nullptr) {
        void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
        GXInternalTaskPool_Dtor(global_tp);
        auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
        h_vtbl[14](sys_heap, global_tp);
        *reinterpret_cast<uint64_t*>(GX_VMA(0x56a6c28ULL)) = 0;
    }
}

// ============================================================================
// [36] 0x21b7050 (912 B) - GXInternalTaskPool_InitializeGlobal
// ============================================================================
bool GXInternalTaskPool_InitializeGlobal(uint32_t pool_count, uint64_t tasks_per_pool) {
    // Scene bootstrap (`eboot.bin+0x1d96c43`) destroys and re-initializes the global task pool
    // with hardcoded PS4 `pool_count = 6, tasks_per_pool = 0x190`. Keep slot count aligned with
    // active `GXWorkerTaskPool` workers (`6 + extra`) so extra worker IDs never index past slots.
    const uint32_t min_pools = 6u + gx_adhoc_opt::ExtraWorkerCount();
    if (pool_count < min_pools) {
        pool_count = min_pools;
    }
    if (tasks_per_pool < 0x200ULL && gx_adhoc_opt::DequeFastEnabled()) {
        tasks_per_pool = 0x200ULL;
    }
    auto** sys_heap_slot = reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
    void* sys_heap = *sys_heap_slot;
    auto* global_tp = static_cast<uint8_t*>(
        (*reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap))[11](sys_heap, 0x10ULL, 0x08ULL));
    if (global_tp == nullptr) {
        *reinterpret_cast<uint64_t*>(GX_VMA(0x56a6c28ULL)) = 0;
        return false;
    }

    *reinterpret_cast<uint64_t*>(global_tp + 0x00) = 0;
    *reinterpret_cast<uint32_t*>(global_tp + 0x08) = 0;
    *reinterpret_cast<void**>(GX_VMA(0x56a6c28ULL)) = global_tp;

    sys_heap = *sys_heap_slot;
    size_t slots_alloc_sz = (static_cast<size_t>(pool_count) * 0x60ULL) | 0x10ULL;
    auto* raw_slots = static_cast<uint8_t*>(
        (*reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap))[11](sys_heap, slots_alloc_sz, 0x10ULL));

    uint8_t* slots_base = nullptr;
    if (raw_slots != nullptr) {
        for (uint32_t i = 0; i < pool_count; ++i) {
            uint8_t* s = raw_slots + static_cast<size_t>(i) * 0x60ULL;
            if (reinterpret_cast<uintptr_t>(s) != ~0xFULL) {
                *reinterpret_cast<uint32_t*>(s + 0x28) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x20) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x18) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x10) = 0;
                s[0x40] = 0;

                uint8_t* mtx = s + 0x30;
                *reinterpret_cast<uint64_t*>(mtx) = GX_VMA(0x52b6230ULL);
                if (!reinterpret_cast< bool (*)(void*) >(GX_VMA(0x207ee80ULL))(mtx)) {
                    if (reinterpret_cast<FnIntPtr>(GX_VMA(0x2083fe0ULL))(s + 0x38) == 0) {
                        s[0x40] = 1;
                    }
                }

                *reinterpret_cast<uint32_t*>(s + 0x68) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x60) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x58) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x50) = 0;
                *reinterpret_cast<uint64_t*>(s + 0x48) = 0;
            }
        }
        slots_base = raw_slots + 0x10ULL;
        *reinterpret_cast<uint64_t*>(raw_slots + 0x08) = pool_count;
        *reinterpret_cast<void**>(raw_slots + 0x00) = raw_slots;
    }

    *reinterpret_cast<uint8_t**>(global_tp + 0x00) = slots_base;

    if (pool_count != 0) {
        uint32_t usable_tasks = static_cast<uint32_t>(tasks_per_pool) - 1u;
        size_t nodes_alloc_sz = static_cast<size_t>(usable_tasks) * 0x28ULL + 0x10ULL;
        size_t ring_alloc_sz = static_cast<size_t>( static_cast<uint32_t>(tasks_per_pool) ) * 8ULL;

        for (uint32_t idx = 0; idx < pool_count; ++idx) {
            uint8_t* cur_slots = *reinterpret_cast<uint8_t**>(global_tp + 0x00);
            uint8_t* slot = cur_slots + static_cast<size_t>(idx) * 0x60ULL;
            *reinterpret_cast<uint32_t*>(slot + 0x40) = idx;

            sys_heap = *sys_heap_slot;
            auto* raw_nodes = static_cast<uint8_t*>(
                (*reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap))[11](
                    sys_heap, nodes_alloc_sz, 0x10ULL));
            if (raw_nodes == nullptr) {
                *reinterpret_cast<uint64_t*>(slot + 0x08) = 0;
                continue;
            }

            for (uint32_t t = 0; t < usable_tasks; ++t) {
                uint8_t* n_ptr = raw_nodes + 0x18ULL + static_cast<size_t>(t) * 0x28ULL;
                if (reinterpret_cast<uintptr_t>(n_ptr) != 8ULL) {
                    *reinterpret_cast<uint64_t*>(n_ptr - 0x08) = GX_VMA(0x535fbf0ULL);
                    *reinterpret_cast<uint32_t*>(n_ptr + 0x18) = 0;
                    *reinterpret_cast<uint32_t*>(n_ptr + 0x10) = 0;
                    *reinterpret_cast<uint64_t*>(n_ptr + 0x08) = 0;
                    *reinterpret_cast<uint64_t*>(n_ptr + 0x00) = 0;
                }
            }
            *reinterpret_cast<uint64_t*>(raw_nodes + 0x08) = usable_tasks;
            *reinterpret_cast<void**>(raw_nodes + 0x00) = raw_nodes;
            uint8_t* nodes_array = raw_nodes + 0x10ULL;
            *reinterpret_cast<uint8_t**>(slot + 0x08) = nodes_array;

            sys_heap = *sys_heap_slot;
            auto* ring_buf = static_cast<uint8_t**>(
                (*reinterpret_cast<void* (***)(void*, size_t)>(sys_heap))[10](sys_heap, ring_alloc_sz));
            *reinterpret_cast<uint8_t***>(slot + 0x00) = ring_buf;

            if (ring_buf != nullptr) {
                for (uint32_t t = 0; t < usable_tasks; ++t) {
                    ring_buf = *reinterpret_cast<uint8_t***>(slot + 0x00);
                    ring_buf[t] = *reinterpret_cast<uint8_t**>(slot + 0x08) + static_cast<size_t>(t) * 0x28ULL;
                }
                ring_buf[usable_tasks] = nullptr;
                *reinterpret_cast<uint32_t*>(slot + 0x10) = 0;
                *reinterpret_cast<uint32_t*>(slot + 0x14) = usable_tasks;
                *reinterpret_cast<uint32_t*>(slot + 0x18) = static_cast<uint32_t>(tasks_per_pool);
            } else {
                uint8_t* n_arr = *reinterpret_cast<uint8_t**>(slot + 0x08);
                if (n_arr != nullptr) {
                    void* owner_h = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(n_arr);
                    auto* oh_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_h);
                    oh_vtbl[14](owner_h, *reinterpret_cast<void**>(n_arr - 0x10));
                    *reinterpret_cast<uint64_t*>(slot + 0x08) = 0;
                }
                void* r_ptr = *reinterpret_cast<void**>(slot + 0x00);
                if (r_ptr != nullptr) {
                    uint8_t* fs_base = gx_read_fs_base();
                    auto* tls_blk = reinterpret_cast<uint8_t*>(
                        fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e44a8ULL)));
                    void* free_h = *reinterpret_cast<void**>(tls_blk + 0x10);
                    *reinterpret_cast<uint64_t*>(tls_blk + 0x10) = 0;
                    if (free_h == nullptr) {
                        free_h = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(r_ptr);
                        if (free_h == nullptr) {
                            reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                                reinterpret_cast<const char*>(GX_VMA(0x493bac3ULL)),
                                0x64,
                                reinterpret_cast<const char*>(GX_VMA(0x4940207ULL)));
                        }
                    }
                    auto* fh_vtbl = *reinterpret_cast<void (***)(void*, void*)>(free_h);
                    fh_vtbl[14](free_h, r_ptr);
                    *reinterpret_cast<uint64_t*>(slot + 0x00) = 0;
                }
            }
        }
    }

    *reinterpret_cast<uint32_t*>(global_tp + 0x08) = pool_count;
    return true;
}

// ============================================================================
// [37] 0x21b7010 (60 B) - GXInternalTaskPool_CreateRangeTask
// ============================================================================
void* GXInternalTaskPool_CreateRangeTask(void* callback, const void* range_desc, uint32_t worker_id) {
    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    const uint32_t slot_cnt = *reinterpret_cast<const uint32_t*>(global_tp + 0x08);
    const uint32_t safe_id = (slot_cnt != 0u && worker_id >= slot_cnt) ? (worker_id % slot_cnt) : worker_id;
    uint8_t* slot_ptr = *reinterpret_cast<uint8_t**>(global_tp + 0x00) + static_cast<size_t>(safe_id) * 0x60ULL;
    auto* task = static_cast<uint8_t*>(GXInternalTaskPool_AllocateTaskNode(slot_ptr));
    const auto* r = static_cast<const uint8_t*>(range_desc);
    *reinterpret_cast<void**>(task + 0x08) = callback;
    *reinterpret_cast<uint32_t*>(task + 0x18) = *reinterpret_cast<const uint32_t*>(r + 0x08);
    *reinterpret_cast<uint64_t*>(task + 0x10) = *reinterpret_cast<const uint64_t*>(r + 0x00);
    return task;
}

// ============================================================================
// [38] 0x21b7000 (1 B) - GXInternalTaskPool_NoOp
// ============================================================================
void GXInternalTaskPool_NoOp() {
    return;
}

// ============================================================================
// [39] 0x21b6fe0 (32 B) - GXRenderSystem_FlushWorkerTaskPoolIfActive
// ============================================================================
void GXRenderSystem_FlushWorkerTaskPoolIfActive() {
    auto* render_mgr = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    if (*reinterpret_cast<uint8_t*>(render_mgr + 0x2e0) != 0) {
        GXWorkerTaskPool_FlushAndExecuteAllTasks(render_mgr + 0x278);
    }
}

// ============================================================================
// [40] 0x21b6f10 (196 B) - GXRenderSystem_DispatchParallelRangeTask
// ============================================================================
void GXRenderSystem_DispatchParallelRangeTask(
    void* callback, const void* range_desc, uint32_t max_workers, uint8_t wait_flush_mode) {
    auto** render_mgr_slot = reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    uint8_t* worker_pool = *render_mgr_slot + 0x278ULL;

    auto* global_tp = *reinterpret_cast<uint8_t**>(GX_VMA(0x56a6c28ULL));
    auto* task = static_cast<uint8_t*>(
        GXInternalTaskPool_AllocateTaskNode(*reinterpret_cast<void**>(global_tp + 0x00)));
    const auto* r = static_cast<const uint8_t*>(range_desc);
    *reinterpret_cast<void**>(task + 0x08) = callback;
    *reinterpret_cast<uint32_t*>(task + 0x18) = *reinterpret_cast<const uint32_t*>(r + 0x08);
    *reinterpret_cast<uint64_t*>(task + 0x10) = *reinterpret_cast<const uint64_t*>(r + 0x00);

    uint8_t* mgr = *render_mgr_slot;
    if (*reinterpret_cast<uint8_t*>(mgr + 0x2e0) != 0) {
        GXWorkerTaskPool_FlushAndExecuteAllTasks(mgr + 0x278);
    }
    g_gx_pool_flush_epoch.fetch_add(1ULL, std::memory_order_release);

    auto* master_worker = *reinterpret_cast<uint8_t**>(worker_pool + 0x00);
    {
        auto* t_vtbl = *reinterpret_cast<bool (***)(void*, void*)>(task);
        if (!t_vtbl[3](task, *reinterpret_cast<void**>(master_worker + 0x08))) {
            if (!g_gx_fast_deques.Push(worker_pool, 0u, task)) {
                reinterpret_cast<void (*)(void*, void*)>(GX_VMA(0xe47ab0ULL))(master_worker + 0x18, task);
            }
        }
    }

    GXWorkerTaskPool_WakeWorkers(worker_pool, nullptr, max_workers);
    if (wait_flush_mode != 0) {
        GXWorkerTaskPool_FlushAndExecuteAllTasks(worker_pool);
    } else {
        GXWorkerTaskPool_WaitForIdleWorkers(worker_pool);
    }
}

// ============================================================================
// [41] 0x21b6d20 (484 B) - GXInternalTaskPool_Dtor
// ============================================================================
void GXInternalTaskPool_Dtor(void* self) {
    auto* tp = static_cast<uint8_t*>(self);
    auto* slots_base = *reinterpret_cast<uint8_t**>(tp + 0x00);
    if (slots_base == nullptr) {
        return;
    }

    void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
    uint64_t slot_count = *reinterpret_cast<uint64_t*>(slots_base - 0x08);

    for (uint64_t i = 0; i < slot_count; ++i) {
        uint8_t* slot = slots_base + i * 0x60ULL;
        auto* nodes_arr = *reinterpret_cast<uint8_t**>(slot + 0x08);
        if (nodes_arr != nullptr) {
            void* owner_h = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(nodes_arr);
            auto* oh_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_h);
            oh_vtbl[14](owner_h, *reinterpret_cast<void**>(nodes_arr - 0x10));
            *reinterpret_cast<uint64_t*>(slot + 0x08) = 0;
        }

        void* ring_ptr = *reinterpret_cast<void**>(slot + 0x00);
        if (ring_ptr != nullptr) {
            uint8_t* fs_base = gx_read_fs_base();
            auto* tls_blk = reinterpret_cast<uint8_t*>(
                fs_base + static_cast<uint64_t>(gx_guest_tls_offset(0x53e44a8ULL)));
            void* free_h = *reinterpret_cast<void**>(tls_blk + 0x10);
            *reinterpret_cast<uint64_t*>(tls_blk + 0x10) = 0;
            if (free_h == nullptr) {
                free_h = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(ring_ptr);
                if (free_h == nullptr) {
                    reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                        reinterpret_cast<const char*>(GX_VMA(0x493bac3ULL)),
                        0x64,
                        reinterpret_cast<const char*>(GX_VMA(0x4940207ULL)));
                }
            }
            auto* fh_vtbl = *reinterpret_cast<void (***)(void*, void*)>(free_h);
            fh_vtbl[14](free_h, ring_ptr);
            *reinterpret_cast<uint64_t*>(slot + 0x00) = 0;
        }

        uint8_t* mtx_obj = slot + 0x20;
        *reinterpret_cast<uint64_t*>(mtx_obj + 0x00) = GX_VMA(0x52b6230ULL);
        if (reinterpret_cast< bool (*)(void*) >(GX_VMA(0x207ee80ULL))(mtx_obj)) {
            uint32_t err = static_cast<uint32_t>(
                reinterpret_cast<FnIntPtr>(GX_VMA(0x2bbfee8ULL))(mtx_obj + 0x08));
            if (err != 0x80020010u) {
                if (err != 0) {
                    if (err == 0x80020016u) {
                        reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                            reinterpret_cast<const char*>(GX_VMA(0x493c20eULL)),
                            0x55,
                            reinterpret_cast<const char*>(GX_VMA(0x493c275ULL)));
                    }
                    reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                        reinterpret_cast<const char*>(GX_VMA(0x493c20eULL)),
                        0x57,
                        reinterpret_cast<const char*>(GX_VMA(0x493c2aeULL)));
                }
                mtx_obj[0x10] = 0;
            }
        }
        *reinterpret_cast<uint64_t*>(mtx_obj + 0x00) = GX_VMA(0x53b2fa0ULL);
        if (mtx_obj[0x10] != 0) {
            uint32_t err = static_cast<uint32_t>(
                reinterpret_cast<FnIntPtr>(GX_VMA(0x2bbfee8ULL))(mtx_obj + 0x08));
            if (err != 0x80020010u) {
                if (err != 0) {
                    if (err == 0x80020016u) {
                        reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                            reinterpret_cast<const char*>(GX_VMA(0x493c20eULL)),
                            0x55,
                            reinterpret_cast<const char*>(GX_VMA(0x493c275ULL)));
                    }
                    reinterpret_cast<void (*)(const char*, uint32_t, const char*)>(GX_VMA(0x20b55b0ULL))(
                        reinterpret_cast<const char*>(GX_VMA(0x493c20eULL)),
                        0x57,
                        reinterpret_cast<const char*>(GX_VMA(0x493c2aeULL)));
                }
                mtx_obj[0x10] = 0;
            }
        }
    }

    auto* sh_vtbl = *reinterpret_cast<void (***)(void*, void*)>(sys_heap);
    sh_vtbl[14](sys_heap, *reinterpret_cast<void**>(slots_base - 0x10));
    *reinterpret_cast<uint64_t*>(tp + 0x00) = 0;
}

// ============================================================================
// [42] 0x21b6be0 (175 B) - GXRenderThread_CreateAndStart
// ============================================================================
void* GXRenderThread_CreateAndStart(
    void* arg1, void* owner, uint64_t* out_ctx_handle,
    uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3) {
    uint64_t init_params[4] = {p0, p1, p2, p3};
    void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
    auto* raw_rt = static_cast<uint8_t*>(
        (*reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap))[11](sys_heap, 0xa0ULL, 0x08ULL));
    if (raw_rt == nullptr) {
        return nullptr;
    }

    GXRenderThread_Ctor(raw_rt, arg1, owner, init_params);
    uint8_t* ev_ready = raw_rt + 0x68;
    {
        auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev_ready);
        e_vtbl[3](ev_ready, 0xFFFFFFFFu);
    }
    *out_ctx_handle = *reinterpret_cast<uint64_t*>(raw_rt + 0x98);
    return raw_rt;
}

// ============================================================================
// [43] 0x21b6aa0 (305 B) - GXRenderThread_SyncAndSubmitFrame
// ============================================================================
void GXRenderThread_SyncAndSubmitFrame(
    void* self, uint8_t skip_kick, uint8_t sync_vsync, void* frame_callback) {
    auto* rt = static_cast<uint8_t*>(self);
    auto* owner = *reinterpret_cast<uint8_t**>(rt + 0x88);

    if (*reinterpret_cast<uint8_t*>(owner + 0x72) != 0) {
        if (sync_vsync != 0) {
            uint8_t* ev68 = rt + 0x68;
            auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
            e_vtbl[3](ev68, 0xFFFFFFFFu);
            *reinterpret_cast<uint8_t*>(rt + 0x11) = 1;
        }
        if (skip_kick != 0) {
            return;
        }
        uint8_t* ev68 = rt + 0x68;
        {
            auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
            e_vtbl[3](ev68, 0xFFFFFFFFu);
        }
        *reinterpret_cast<void**>(rt + 0x20) = frame_callback;
        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev68, 0);
        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(rt + 0x28, 1);
        return;
    }

    if (skip_kick != 0) {
        uint8_t* ev68 = rt + 0x68;
        auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
        e_vtbl[3](ev68, 0xFFFFFFFFu);
    }

    if (sync_vsync != 0) {
        auto* render_mgr = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
        owner = *reinterpret_cast<uint8_t**>(rt + 0x88);
        uint8_t vsync_val = *reinterpret_cast<uint8_t*>(owner + 0x44);
        *reinterpret_cast<uint8_t*>(render_mgr + 0x104) = vsync_val;

        auto* cur_it = *reinterpret_cast<uint8_t**>(render_mgr + 0x90);
        auto* end_it = *reinterpret_cast<uint8_t**>(render_mgr + 0x98);
        while (cur_it != end_it) {
            auto* sub_obj = *reinterpret_cast<uint8_t**>(cur_it + 0x08);
            *reinterpret_cast<uint8_t*>(sub_obj + 0x08) = vsync_val;
            cur_it += 0xb0ULL;
        }
        *reinterpret_cast<uint8_t*>(GX_VMA(0x513ac84ULL)) = vsync_val;
    }

    if (frame_callback != nullptr) {
        *reinterpret_cast<void**>(rt + 0x20) = frame_callback;
        uint8_t* ev68 = rt + 0x68;
        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev68, 0);
        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(rt + 0x28, 1);
        auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
        e_vtbl[3](ev68, 0xFFFFFFFFu);
    }
}

// ============================================================================
// [44] 0x21b6910 (399 B) - GXRenderThread_ThreadMainLoop
// ============================================================================
void GXRenderThread_ThreadMainLoop(void* self) {
    auto* rt = static_cast<uint8_t*>(self);
    auto* params = *reinterpret_cast<const uint64_t**>(rt + 0x90);
    reinterpret_cast<void (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t)>(GX_VMA(0x2165300ULL))(
        rt + 0x98, params[0], params[1], params[2], params[3]);
    *reinterpret_cast<uint64_t*>(rt + 0x90) = 0;

    uint8_t* ev68 = rt + 0x68;
    uint8_t* ev28 = rt + 0x28;
    uint8_t* ev48 = rt + 0x48;

    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev68, 1);
    {
        auto* e28_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev28);
        e28_vtbl[3](ev28, 0xFFFFFFFFu);
    }
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev28, 0);

    while (*reinterpret_cast<uint8_t*>(rt + 0x10) == 0) {
        if (*reinterpret_cast<uint8_t*>(GX_VMA(0x55406c0ULL)) != 0) {
            reinterpret_cast< void (*)(uint32_t) >(GX_VMA(0x2bbfe68ULL))(0x9c40u);
        }

        if (*reinterpret_cast<uint64_t*>(rt + 0x18) != 0) {
            reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev48, 0);
            void* render_mgr = *reinterpret_cast<void**>(GX_VMA(0x55406c8ULL));
            reinterpret_cast<void (*)(void*, void*)>(GX_VMA(0x2199af0ULL))(
                render_mgr, *reinterpret_cast<void**>(rt + 0x18));
            *reinterpret_cast<uint64_t*>(rt + 0x18) = 0;
            reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev48, 1);
        }

        void* cb = *reinterpret_cast<void**>(rt + 0x20);
        if (cb != nullptr) {
            if (*reinterpret_cast<uint8_t*>(rt + 0x11) != 0) {
                auto* render_mgr = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
                auto* owner = *reinterpret_cast<uint8_t**>(rt + 0x88);
                uint8_t vsync_val = *reinterpret_cast<uint8_t*>(owner + 0x44);
                *reinterpret_cast<uint8_t*>(render_mgr + 0x104) = vsync_val;

                auto* cur_it = *reinterpret_cast<uint8_t**>(render_mgr + 0x90);
                auto* end_it = *reinterpret_cast<uint8_t**>(render_mgr + 0x98);
                while (cur_it != end_it) {
                    auto* sub_obj = *reinterpret_cast<uint8_t**>(cur_it + 0x08);
                    *reinterpret_cast<uint8_t*>(sub_obj + 0x08) = vsync_val;
                    cur_it += 0xb0ULL;
                }
                *reinterpret_cast<uint8_t*>(GX_VMA(0x513ac84ULL)) = vsync_val;
            }

            auto* cb_vtbl = *reinterpret_cast<FnVoidPtrU32**>(cb);
            auto* owner = *reinterpret_cast<uint8_t**>(rt + 0x88);
            cb_vtbl[0](cb, *reinterpret_cast<uint32_t*>(owner + 0x40));
            *reinterpret_cast<uint64_t*>(rt + 0x20) = 0;
        }

        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev68, 1);
        {
            auto* e28_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev28);
            e28_vtbl[3](ev28, 0xFFFFFFFFu);
        }
        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev28, 0);
    }
}

// ============================================================================
// [45] 0x21b68f0 (22 B) - GXRenderThread_TryWaitFrameComplete
// ============================================================================
bool GXRenderThread_TryWaitFrameComplete(void* self) {
    auto* ev68 = static_cast<uint8_t*>(self) + 0x68;
    auto* vtbl = *reinterpret_cast<FnIntPtr**>(ev68);
    return vtbl[4](ev68) != 0;
}

// ============================================================================
// [46] 0x21b68d0 (19 B) - GXRenderThread_WaitFrameComplete
// ============================================================================
void GXRenderThread_WaitFrameComplete(void* self) {
    auto* ev68 = static_cast<uint8_t*>(self) + 0x68;
    auto* vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
    vtbl[3](ev68, 0xFFFFFFFFu);
}

// ============================================================================
// [47] 0x21b6850 (127 B) - GXRenderThread_KickCommandBuffer
// ============================================================================
void GXRenderThread_KickCommandBuffer(void* self, void* cmd_buf, void* callback) {
    auto* rt = static_cast<uint8_t*>(self);
    uint8_t* ev68 = rt + 0x68;
    {
        auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
        e_vtbl[3](ev68, 0xFFFFFFFFu);
    }

    *reinterpret_cast<void**>(rt + 0x18) = cmd_buf;
    auto* owner = *reinterpret_cast<uint8_t**>(rt + 0x88);
    if (*reinterpret_cast<uint8_t*>(owner + 0x72) != 0) {
        *reinterpret_cast<void**>(rt + 0x20) = callback;
    }

    auto* render_mgr = *reinterpret_cast<uint8_t**>(GX_VMA(0x55406c8ULL));
    if (*reinterpret_cast<uint64_t*>(render_mgr + 0x640) != 0) {
        *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6cbaULL)) = *reinterpret_cast<uint8_t*>(GX_VMA(0x56a6cb9ULL));
    }

    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(ev68, 0);
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(rt + 0x28, 1);
}

// ============================================================================
// [48] 0x21b6770 (224 B) - GXRenderThread_Dtor
// ============================================================================
void GXRenderThread_Dtor(void* self) {
    auto* rt = static_cast<uint8_t*>(self);
    *reinterpret_cast<uint64_t*>(rt + 0x00) = GX_VMA(0x535fbc0ULL);

    if (*reinterpret_cast<uint64_t*>(rt + 0x08) != 0) {
        uint8_t* ev68 = rt + 0x68;
        {
            auto* e_vtbl = *reinterpret_cast<FnVoidPtrU32**>(ev68);
            e_vtbl[3](ev68, 0xFFFFFFFFu);
        }
        *reinterpret_cast<uint8_t*>(rt + 0x10) = 1;
        reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(rt + 0x28, 1);

        auto* thr = *reinterpret_cast<uint8_t**>(rt + 0x08);
        reinterpret_cast<void (*)(void*, uint32_t)>(GX_VMA(0x263b6a0ULL))(thr + 0x08, 0xFFFFFFFFu);
        thr = *reinterpret_cast<uint8_t**>(rt + 0x08);
        if (thr != nullptr) {
            void* owner_h = reinterpret_cast<FnPtrPtr>(GX_VMA(0x207b720ULL))(thr);
            auto* thr_vtbl = *reinterpret_cast<FnVoidPtr**>(thr);
            thr_vtbl[1](thr);
            auto* h_vtbl = *reinterpret_cast<void (***)(void*, void*)>(owner_h);
            h_vtbl[14](owner_h, thr);
            *reinterpret_cast<uint64_t*>(rt + 0x08) = 0;
        }
    }

    auto destroy_ev = [](uint8_t* ev) {
        *reinterpret_cast<uint64_t*>(ev) = GX_VMA(0x52b97a0ULL);
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x207e5c0ULL))(ev);
        reinterpret_cast<FnVoidPtr>(GX_VMA(0x207e4f0ULL))(ev);
    };

    destroy_ev(rt + 0x68);
    destroy_ev(rt + 0x48);
    destroy_ev(rt + 0x28);
}

// ============================================================================
// [49] 0x21b6750 (28 B) - GXRenderThread_DeletingDtor
// ============================================================================
void GXRenderThread_DeletingDtor(void* self) {
    GXRenderThread_Dtor(self);
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x2bbe588ULL))(self);
}

// ============================================================================
// [50] 0x21b6620 (304 B) - GXRenderThread_Ctor
// ============================================================================
void GXRenderThread_Ctor(void* self, void* arg1, void* owner, void* init_params) {
    auto* rt = static_cast<uint8_t*>(self);
    *reinterpret_cast<uint64_t*>(rt + 0x00) = GX_VMA(0x535fbc0ULL);
    *reinterpret_cast<uint64_t*>(rt + 0x08) = 0;
    *reinterpret_cast<uint16_t*>(rt + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(rt + 0x20) = 0;
    *reinterpret_cast<uint64_t*>(rt + 0x18) = 0;

    *reinterpret_cast<uint32_t*>(rt + 0x40) = 0;
    *reinterpret_cast<uint64_t*>(rt + 0x28) = GX_VMA(0x52b97a0ULL);
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e690ULL))(rt + 0x28, 0);

    *reinterpret_cast<uint32_t*>(rt + 0x60) = 0;
    *reinterpret_cast<uint64_t*>(rt + 0x48) = GX_VMA(0x52b97a0ULL);
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e690ULL))(rt + 0x48, 0);

    *reinterpret_cast<uint32_t*>(rt + 0x80) = 0;
    *reinterpret_cast<uint64_t*>(rt + 0x68) = GX_VMA(0x52b97a0ULL);
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e690ULL))(rt + 0x68, 0);

    *reinterpret_cast<void**>(rt + 0x88) = owner;
    *reinterpret_cast<void**>(rt + 0x90) = init_params;
    *reinterpret_cast<uint64_t*>(rt + 0x98) = 0;

    void* sys_heap = *reinterpret_cast<void**>(GX_VMA(0x5540680ULL));
    void* thr_obj = (*reinterpret_cast<void* (***)(void*, size_t, size_t)>(sys_heap))[11](
        sys_heap, 0xc8ULL, 0x08ULL);
    if (thr_obj != nullptr) {
        reinterpret_cast<void (*)(void*, void*, uint32_t, void*, const char*, uint32_t)>(GX_VMA(0x208afe0ULL))(
            thr_obj,
            rt,
            0x20000u,
            arg1,
            reinterpret_cast<const char*>(GX_VMA(0x494022cULL)), // "GXRenderThread"
            0);
    }

    *reinterpret_cast<void**>(rt + 0x08) = thr_obj;
    reinterpret_cast<FnVoidPtr>(GX_VMA(0x208b9e0ULL))(thr_obj);
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(rt + 0x28, 0);
    reinterpret_cast<FnVoidPtrU32>(GX_VMA(0x207e780ULL))(rt + 0x48, 1);
}

// ============================================================================
// [51] 0x21b6420 (511 B) - GXSortedRenderItemBuffer_MergeTwoSortedRuns
// ============================================================================
void* GXSortedRenderItemBuffer_MergeTwoSortedRuns(
    void* out_result,
    const uint8_t* first1,
    const uint8_t* last1,
    const uint8_t* first2,
    const uint8_t* last2,
    uint8_t* dst_container_holder) {
    auto* dst_vec = *reinterpret_cast<uint8_t**>(dst_container_holder + 0x20);
    bool run2_empty = (first2 == last2);

    auto push_item_from_run1 = [&](const uint8_t* item) {
        auto* cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
        auto* end = *reinterpret_cast<uint8_t**>(dst_vec + 0x10);
        if (cur < end) {
            *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = cur + 0x10;
            *reinterpret_cast<uint32_t*>(cur + 0x08) = *reinterpret_cast<const uint32_t*>(item + 0x08);
            *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(item + 0x00);
        } else {
            uint8_t* next_cur = nullptr;
            if (cur != nullptr) {
                *reinterpret_cast<uint64_t*>(cur + 0x08) = *reinterpret_cast<const uint64_t*>(item + 0x08);
                *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(item + 0x00);
                dst_vec = *reinterpret_cast<uint8_t**>(dst_container_holder + 0x20);
                next_cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
            }
            next_cur += 0x10;
            *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = next_cur;
            *reinterpret_cast<uint8_t**>(dst_vec + 0x10) = next_cur;
        }
    };

    auto push_item_from_run2 = [&](const uint8_t* item) {
        auto* cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
        auto* end = *reinterpret_cast<uint8_t**>(dst_vec + 0x10);
        if (cur < end) {
            *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = cur + 0x10;
            *reinterpret_cast<uint32_t*>(cur + 0x08) = *reinterpret_cast<const uint32_t*>(item + 0x08);
            *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(item + 0x00);
        } else {
            uint8_t* next_cur = nullptr;
            if (cur != nullptr) {
                *reinterpret_cast<uint64_t*>(cur + 0x08) = *reinterpret_cast<const uint64_t*>(item + 0x08);
                *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(item + 0x00);
                dst_vec = *reinterpret_cast<uint8_t**>(dst_container_holder + 0x20);
                next_cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
            }
            next_cur += 0x10;
            *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = next_cur;
            *reinterpret_cast<uint8_t**>(dst_vec + 0x10) = next_cur;
        }
    };

    if (first1 != last1 && first2 != last2) {
        for (;;) {
            uint32_t key2 = *reinterpret_cast<const uint32_t*>(first2 + 0x08);
            uint32_t key1 = *reinterpret_cast<const uint32_t*>(first1 + 0x08);
            if (key2 >= key1) {
                push_item_from_run1(first1);
                first1 += 0x10;
                if (first1 == last1) {
                    *reinterpret_cast<uint8_t**>(dst_container_holder + 0x20) = dst_vec;
                    run2_empty = false;
                    break;
                }
            } else {
                push_item_from_run2(first2);
                first2 += 0x10;
                run2_empty = (first2 == last2);
                if (first1 == last1 || run2_empty) {
                    break;
                }
            }
        }
    }

    if (first1 != last1) {
        while (first1 != last1) {
            auto* cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
            auto* end = *reinterpret_cast<uint8_t**>(dst_vec + 0x10);
            if (cur < end) {
                *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = cur + 0x10;
                *reinterpret_cast<uint32_t*>(cur + 0x08) = *reinterpret_cast<const uint32_t*>(first1 + 0x08);
                *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(first1 + 0x00);
            } else {
                uint8_t* next_cur = nullptr;
                if (cur != nullptr) {
                    *reinterpret_cast<uint64_t*>(cur + 0x08) = *reinterpret_cast<const uint64_t*>(first1 + 0x08);
                    *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(first1 + 0x00);
                    next_cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
                }
                next_cur += 0x10;
                *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = next_cur;
                *reinterpret_cast<uint8_t**>(dst_vec + 0x10) = next_cur;
            }
            first1 += 0x10;
        }
    }

    *reinterpret_cast<uint8_t**>(dst_container_holder + 0x20) = dst_vec;

    if (!run2_empty) {
        while (first2 != last2) {
            auto* cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
            auto* end = *reinterpret_cast<uint8_t**>(dst_vec + 0x10);
            if (cur < end) {
                *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = cur + 0x10;
                *reinterpret_cast<uint32_t*>(cur + 0x08) = *reinterpret_cast<const uint32_t*>(first2 + 0x08);
                *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(first2 + 0x00);
            } else {
                uint8_t* next_cur = nullptr;
                if (cur != nullptr) {
                    *reinterpret_cast<uint64_t*>(cur + 0x08) = *reinterpret_cast<const uint64_t*>(first2 + 0x08);
                    *reinterpret_cast<uint64_t*>(cur + 0x00) = *reinterpret_cast<const uint64_t*>(first2 + 0x00);
                    next_cur = *reinterpret_cast<uint8_t**>(dst_vec + 0x08);
                }
                next_cur += 0x10;
                *reinterpret_cast<uint8_t**>(dst_vec + 0x08) = next_cur;
                *reinterpret_cast<uint8_t**>(dst_vec + 0x10) = next_cur;
            }
            first2 += 0x10;
        }
    }

    auto* out = static_cast<uint8_t*>(out_result);
    *reinterpret_cast<uint64_t*>(out + 0x18) = 0;
    *reinterpret_cast<uint64_t*>(out + 0x10) = 0;
    *reinterpret_cast<uint64_t*>(out + 0x08) = 0;
    *reinterpret_cast<uint64_t*>(out + 0x00) = 0;
    *reinterpret_cast<uint8_t**>(out + 0x20) = dst_vec;
    return out_result;
}

} // extern "C"

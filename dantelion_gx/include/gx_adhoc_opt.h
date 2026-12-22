#pragma once

// ============================================================================
// Bloodborne PC Port - Track #2 (`AdhocDraw` / `CPU 1`) Optimization Control
// and Zero-Contention Telemetry Bridge
//
// Env toggle:
//   BB_ADHOC_OPT=1 (default ON)  - Enable Track #2 CPU-1 optimizations
//   BB_ADHOC_OPT=0               - Disable all Track #2 optimizations (A/B)
//
// Zero static TLS: uses stack-pointer-hashed 16-shard cache-line-padded
// atomics so multi-threaded GXWorker hot paths never bounce cache lines and
// PT_TLS size stays unchanged.
// ============================================================================

#include <atomic>
#include <cstdint>
#include <cstdlib>

#include "gx_runtime_flags.h"
#include "gx_runtime_vma_and_tls.h"

struct GxAdhocOptCounters {
    static constexpr uint32_t kShards = 16u;
    struct alignas(64) Shard {
        std::atomic<uint64_t> frustum_avx2_calls{0};
        std::atomic<uint64_t> skin_avx2_bones{0};
        std::atomic<uint64_t> skin_ident_skips{0};
        std::atomic<uint64_t> deque_fast_ops{0};
        std::atomic<uint64_t> extra_worker_tasks{0};
        std::atomic<uint64_t> rbtree_linear_iters{0};
        std::atomic<uint64_t> tlsf_294_hits{0};
    };
    Shard shards[kShards]{};
    alignas(64) std::atomic<uint32_t> active_workers{6u};
    std::atomic<uint32_t> extra_workers{0u};
    std::atomic<uint32_t> auto_extra_workers{0u};
    std::atomic<uint8_t> telemetry_enabled{0u};
    using XRayRecordFn = void (GX_SYSV_ABI*)(uint64_t tag, uint64_t cycles) noexcept;
    std::atomic<XRayRecordFn> xray_record_fn{nullptr};
    std::atomic<uint32_t> xray_sample_counter{0u};
};

extern "C" {
__attribute__((visibility("hidden"))) extern GxAdhocOptCounters g_gx_adhoc_opt_counters;
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_snapshot(uint64_t* out9) noexcept;
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_set_auto_extra_workers(uint32_t n) noexcept;
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_set_telemetry_enabled(uint8_t enabled) noexcept;
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_adhoc_opt_set_xray_recorder(
    GxAdhocOptCounters::XRayRecordFn fn) noexcept;
GX_HOST_IMPORT uint32_t bb_direct_vk_host_cpu_threads() noexcept;
}

namespace gx_adhoc_opt {

inline bool Enabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_AdhocOpt) != 0u;
}

inline bool DequeFastEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_AdhocDeque) != 0u;
}

inline bool RbTreeLinearEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_AdhocRbTree) != 0u;
}

inline bool Tlsf294Enabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_AdhocTlsf) != 0u;
}

inline bool BvhSplitEnabled() noexcept {
    return (GetGxRuntimeFlags().bool_bits & kGxFlag_AdhocBvhSplit) != 0u;
}

// Extra PC GXWorker threads beyond PS4's 6 workers.
// Three PS4 eboot.bin draw-replay sites index fixed-size arrays via `pDefCtx + 0x20a0` (`worker_id`):
//   - Site 1 `0xe58310` (`[r14+0xa0]`, expanded to 16 slots by `gpu/game_engine/`)
//   - Site 2 `0x22d2d22` (`[g_SceneMgr+0x6070]+0x448`, expanded to 16 slots by `gpu/game_engine/`)
//   - Site 3 `0x23824f0` (`[rcx+0x30]`, expanded to 16 slots by `gpu/game_engine/`)
// When `gpu/game_engine/` Mode 2 activates all 3 sites, it publishes a core-count-aware
// `auto_extra_workers` count (`0..6`) via `gx_adhoc_opt_set_auto_extra_workers()`; explicit
// `BB_GX_EXTRA_WORKERS=N` always takes precedence (including `=0` to force 6 workers).
inline uint32_t ExtraWorkerCount() noexcept {
    const auto& flags = GetGxRuntimeFlags();
    if ((flags.bool_bits & kGxFlag_AdhocDeque) == 0u) {
        return 0u;
    }
    if (flags.extra_workers_override >= 0) {
        return static_cast<uint32_t>(flags.extra_workers_override);
    }
    const uint32_t auto_w =
        g_gx_adhoc_opt_counters.auto_extra_workers.load(std::memory_order_relaxed);
    return (auto_w > 6u) ? 6u : auto_w;
}

inline bool TelemetryEnabled() noexcept {
    return g_gx_adhoc_opt_counters.telemetry_enabled.load(std::memory_order_relaxed) != 0u;
}

inline uint32_t ShardIndex() noexcept {
    uint8_t stack_anchor = 0;
    const uintptr_t sp = reinterpret_cast<uintptr_t>(&stack_anchor);
    // Mix bit 20 (1 MiB stack base stride) with bit 14 so sibling worker stacks with
    // power-of-two base alignment hash to distinct 64-byte shards.
    return static_cast<uint32_t>(((sp >> 20) ^ (sp >> 14)) & (GxAdhocOptCounters::kShards - 1u));
}

inline void AddFrustumAvx2Calls(uint64_t n = 1ULL) noexcept {
    if (__builtin_expect(!TelemetryEnabled(), 1)) {
        return;
    }
    g_gx_adhoc_opt_counters.shards[ShardIndex()].frustum_avx2_calls.fetch_add(
        n, std::memory_order_relaxed);
}

inline void AddSkinAvx2Bones(uint64_t bones, uint64_t ident_skips) noexcept {
    if (__builtin_expect(!TelemetryEnabled(), 1)) {
        return;
    }
    auto& s = g_gx_adhoc_opt_counters.shards[ShardIndex()];
    if (bones != 0ULL) {
        s.skin_avx2_bones.fetch_add(bones, std::memory_order_relaxed);
    }
    if (ident_skips != 0ULL) {
        s.skin_ident_skips.fetch_add(ident_skips, std::memory_order_relaxed);
    }
}

inline void AddDequeFastOps(uint64_t n = 1ULL) noexcept {
    if (__builtin_expect(!TelemetryEnabled(), 1)) {
        return;
    }
    g_gx_adhoc_opt_counters.shards[ShardIndex()].deque_fast_ops.fetch_add(
        n, std::memory_order_relaxed);
}

inline void AddExtraWorkerTasks(uint64_t n = 1ULL) noexcept {
    if (__builtin_expect(!TelemetryEnabled(), 1)) {
        return;
    }
    g_gx_adhoc_opt_counters.shards[ShardIndex()].extra_worker_tasks.fetch_add(
        n, std::memory_order_relaxed);
}

inline void AddRbTreeLinearIters(uint64_t n = 1ULL) noexcept {
    if (__builtin_expect(!TelemetryEnabled(), 1)) {
        return;
    }
    g_gx_adhoc_opt_counters.shards[ShardIndex()].rbtree_linear_iters.fetch_add(
        n, std::memory_order_relaxed);
}

inline void AddTlsf294Hits(uint64_t n = 1ULL) noexcept {
    if (__builtin_expect(!TelemetryEnabled(), 1)) {
        return;
    }
    g_gx_adhoc_opt_counters.shards[ShardIndex()].tlsf_294_hits.fetch_add(
        n, std::memory_order_relaxed);
}

inline GxAdhocOptCounters::XRayRecordFn XRayRecorder() noexcept {
    return g_gx_adhoc_opt_counters.xray_record_fn.load(std::memory_order_relaxed);
}

inline bool ShouldSampleXRay1of8() noexcept {
    return (g_gx_adhoc_opt_counters.xray_sample_counter.fetch_add(1u, std::memory_order_relaxed) & 7u) == 0u;
}

inline uint64_t ReadTsc() noexcept {
    return __builtin_ia32_rdtsc();
}

} // namespace gx_adhoc_opt

#pragma once

// ============================================================================
// Bloodborne PC Port - Unified Single-Cache-Line GX Runtime Flags (S3-3)
//
// Replaces 25 `-fno-threadsafe-statics` function-local `static const` getenv
// lambdas across `dantelion_gx` with one 64-byte L1-resident struct initialized
// once at boot (with a lock-protected acquire/release fallback if queried early).
// ============================================================================

#include <cstdint>

#include "gx_runtime_vma_and_tls.h"

struct alignas(64) GxRuntimeFlags {
    uint32_t active_mask;             // +0x00: BB_DIRECT_VULKAN / BB_DIRECT_VULKAN_MASK
    uint32_t v1_eff_mask;             // +0x04: EnabledV1() ? BB_DIRECT_V1_MASK : 0
    uint32_t v2_eff_mask;             // +0x08: EnabledV2() ? BB_DIRECT_V2_MASK : 0
    uint32_t v3_eff_mask;             // +0x0C: EnabledV3() ? BB_DIRECT_V3_MASK : 0
    uint32_t v4_eff_mask;             // +0x10: EnabledV4() ? BB_DIRECT_V4_MASK : 0
    uint32_t v5_eff_mask;             // +0x14: EnabledV5() ? BB_DIRECT_V5_MASK : 0
    uint32_t v6_eff_mask;             // +0x18: EnabledV6() ? BB_DIRECT_V6_MASK : 0
    uint32_t v7_eff_mask;             // +0x1C: EnabledV7() ? BB_DIRECT_V7_MASK : 0
    uint32_t native_vk_mask;          // +0x20: BB_NATIVE_VK_MASK
    uint32_t bool_bits;               // +0x24: packed kGxFlag_* booleans
    int32_t  extra_workers_override;  // +0x28: BB_GX_EXTRA_WORKERS (-1 if unset, else 0..6)
    int32_t  mt_direct_vk_mode;       // +0x2C: BB_MT_DIRECT_VK (0, 1, or 2)
    uint32_t gx_max_workers;          // +0x30: BB_GX_MAX_WORKERS (or core-count default 4/6)
    uint32_t initialized;             // +0x34: 0 = uninit, 1 = ready (acquire/release)
    uint32_t gpu_shadow_mdi_mode;     // +0x38: BB_GPU_SHADOW_MDI (0=off, 1=active, 2=dry-run audit)
    uint32_t gpu_gbuf_mdi_mode;       // +0x3C: BB_GPU_GBUF_MDI (0=off, 1=active, 2=dry-run audit)
};
static_assert(sizeof(GxRuntimeFlags) == 64, "GxRuntimeFlags must fit in one 64-byte cache line");

inline constexpr uint32_t kGxFlag_NativeStream       = 1u << 0;  // BB_NATIVE_STREAM
inline constexpr uint32_t kGxFlag_SsrSpd             = 1u << 1;  // BB_SSR_SPD
inline constexpr uint32_t kGxFlag_DirectRing         = 1u << 2;  // BB_DIRECT_RING
inline constexpr uint32_t kGxFlag_DrawBundle         = 1u << 3;  // BB_DRAW_BUNDLE && DirectRing && V2
inline constexpr uint32_t kGxFlag_DirectShaderBind   = 1u << 4;  // BB_DIRECT_SHADER_BIND && V2
inline constexpr uint32_t kGxFlag_AdhocOpt           = 1u << 5;  // BB_ADHOC_OPT
inline constexpr uint32_t kGxFlag_AdhocDeque         = 1u << 6;  // BB_ADHOC_DEQUE && AdhocOpt
inline constexpr uint32_t kGxFlag_AdhocRbTree        = 1u << 7;  // BB_ADHOC_RBTREE && AdhocOpt
inline constexpr uint32_t kGxFlag_AdhocTlsf          = 1u << 8;  // BB_ADHOC_TLSF && AdhocOpt
inline constexpr uint32_t kGxFlag_AdhocBvhSplit      = 1u << 9;  // BB_ADHOC_BVH_SPLIT && AdhocOpt
inline constexpr uint32_t kGxFlag_KeepIdleMotionBlur = 1u << 10; // BB_KEEP_IDLE_MOTION_BLUR
inline constexpr uint32_t kGxFlag_GParamEmptySnap    = 1u << 11; // BB_GPARAM_EMPTY_SNAP
inline constexpr uint32_t kGxFlag_RqGuided           = 1u << 12; // BB_RQ_GUIDED

extern "C" {
__attribute__((visibility("hidden"))) extern GxRuntimeFlags g_gx_runtime_flags;
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_runtime_flags_init() noexcept;
}

inline const GxRuntimeFlags& GetGxRuntimeFlags() noexcept {
    if (__builtin_expect(__atomic_load_n(&g_gx_runtime_flags.initialized, __ATOMIC_ACQUIRE) == 0u, 0)) {
        gx_runtime_flags_init();
    }
    return g_gx_runtime_flags;
}

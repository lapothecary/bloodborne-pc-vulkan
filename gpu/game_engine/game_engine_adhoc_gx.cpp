// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_adhoc_gx.cpp
//
// Stage 1 Batch 1 — AdhocDraw (`0x0ec4ec0`, `0x0ec7470`, `0x294a400`, `0x29487b0`)
// and per-worker array expansion for Site 1 (`0x0e58310`) & Site 3 (`0x23824f0`).
// Every entry maintains 100% 1:1 PS4 machine parity in Mode 1 (`BB_CPU1_EXP=1`)
// and enables verified architectural optimizations in Mode 2 (`BB_CPU1_EXP=2`).
// ============================================================================

#include "game_engine/game_engine_adhoc_gx.h"
#include "game_engine/game_engine_highfps.h"

#include <algorithm>
#include <array>
#include "game_engine/game_engine_registry.h"
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <vector>

#include "game_engine/game_engine_runtime.h"
#include "render/bb_draw_bisect.h"
#include "render/gpu_skinning_types.h"
#include "shim/bbport_dyn_shadow_policy.h"

namespace Vulkan {
void NoteLegacyGbufTexBind(bool used_ovr) noexcept;
void RecordLegacyGbufPlainProbe(u64 diff0_va, u64 norm0_va, u32 flags) noexcept;
void RecordLegacyGbufOvrProbe(u64 ovr_diff0_va, u64 ovr_norm0_va, u64 slot_diff0_va,
                              u64 slot_norm0_va, u32 flags) noexcept;
bool GpuSkinningEnabledGlobal() noexcept;
GpuSkinningMode GetGpuSkinningMode() noexcept;
bool GpuSkinGbufAuditEnabledGlobal() noexcept;
struct GpuSkinGbufCollectResult;
GpuSkinGbufCollectResult CollectGpuSkinningGbufGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const u8* emit_params,
    const u8* draw_param_src, void* p30_light_env, void* p48_extra_cb, u64 cloth_hook_vtbl,
    u32 pass_mode, u32 layer, u64 disp_lo, u64 disp_hi, u64 vis_lo, u64 vis_hi, u32 requested_lod,
    u64 ge_image_base, bool allow_mixed_skip) noexcept;
bool IsGpuSkinVelMdiActiveGlobal() noexcept;
GpuSkinVelCollectResult CollectGpuSkinningVelGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const u8* emit_params,
    const u8* draw_param_src, u64 cloth_hook_vtbl, u32 layer, u64 disp_lo, u64 disp_hi, u64 vis_lo,
    u64 vis_hi, u32 requested_lod, bool allow_mixed_skip) noexcept;
void EnterScenePassExecuteGlobal() noexcept;
u64 LeaveScenePassExecuteAndSealIfPendingGlobal() noexcept;
GpuSkinShadowCollectResult CollectGpuSkinningModelGlobal(
    const void* entity_id, const u8* model_res, const u8* skin_cache, const void* custom_hook,
    u64 cloth_hook_vtbl, u64 disp_lo, u64 disp_hi, u32 pass_id, u64 ge_image_base,
    u32 requested_lod = 0u, u32 shadow_mat_mask = 0u, u64 vis_lo = ~0ULL, u64 vis_hi = ~0ULL,
    bool allow_mixed_skip = false, const u8* emit_params = nullptr,
    const u8* draw_param_src = nullptr) noexcept;
enum class GpuSkinAuditDrawSrc : u8;
void AuditObservePlaybackDrawGlobal(GpuSkinAuditDrawSrc src, const u8* model_res,
                                    u64 entity_vtbl_rva, s32 pass_type, u32 count, u64 disp_lo,
                                    u64 disp_hi) noexcept;
} // namespace Vulkan

namespace BbGameEngine {
namespace {

constexpr std::uint32_t kMaxExpandedWorkers = 16u;

// Lock-free 8 KiB L1-resident bitmap for `0x228c920` (`GXDrawBucketMap_EnsureKey`, op 0xF8).
// Eliminates ~97% of cross-worker global DLMutex (`mgr + 0x158`) acquisitions on repeated
// 16-bit `(layer, stage, group)` bucket keys during parallel `0x294a400` draw replay.
struct RbBucketNode {
    RbBucketNode* left;     // +0x00
    RbBucketNode* parent;   // +0x08
    RbBucketNode* right;    // +0x10
    std::uint8_t color;     // +0x18
    std::uint8_t is_nil;    // +0x19
    std::uint8_t pad1a[6];  // +0x1a..0x1f
    std::uint32_t key;      // +0x20
    std::uint32_t pad24;    // +0x24
    u8* value;              // +0x28
};
static_assert(offsetof(RbBucketNode, is_nil) == 0x19u);
static_assert(offsetof(RbBucketNode, key) == 0x20u);
static_assert(offsetof(RbBucketNode, value) == 0x28u);

struct BucketPair {
    std::uint32_t key;
    std::uint32_t pad;
    void* value;
};
static_assert(sizeof(BucketPair) == 16u);

alignas(64) std::array<std::atomic<std::uint64_t>, 1024u> g_f8_bitmap{};
alignas(64) std::atomic<u8*> g_f8_active_mgr{nullptr};
std::atomic<RbBucketNode*> g_f8_active_head{nullptr};
std::uint16_t g_f8_dirty_words[1024u]{};
std::uint32_t g_f8_dirty_count = 0u;
bool g_f8_dirty_overflow = false;

inline void ClearF8FastBitmapLocked(u8* mgr, RbBucketNode* head) noexcept {
    if (g_f8_dirty_overflow) {
        for (auto& w : g_f8_bitmap) {
            w.store(0ULL, std::memory_order_relaxed);
        }
    } else {
        for (std::uint32_t i = 0; i < g_f8_dirty_count; ++i) {
            g_f8_bitmap[g_f8_dirty_words[i]].store(0ULL, std::memory_order_relaxed);
        }
    }
    g_f8_dirty_count = 0u;
    g_f8_dirty_overflow = false;
    g_f8_active_head.store(head, std::memory_order_relaxed);
    g_f8_active_mgr.store(mgr, std::memory_order_release);
}

inline void MarkF8FastBitmapLocked(u8* mgr, RbBucketNode* head, std::uint32_t hi16) noexcept {
    u8* cur_mgr = g_f8_active_mgr.load(std::memory_order_relaxed);
    RbBucketNode* cur_head = g_f8_active_head.load(std::memory_order_relaxed);
    if (cur_mgr == nullptr) {
        g_f8_active_head.store(head, std::memory_order_relaxed);
        g_f8_active_mgr.store(mgr, std::memory_order_release);
        cur_mgr = mgr;
        cur_head = head;
    }
    if (cur_mgr != mgr || cur_head != head) {
        return;
    }
    const std::uint32_t word_idx = hi16 >> 6u;
    const std::uint64_t bit = 1ULL << (hi16 & 63u);
    const std::uint64_t prev = g_f8_bitmap[word_idx].fetch_or(bit, std::memory_order_release);
    if (prev == 0ULL) {
        if (g_f8_dirty_count < 1024u) {
            g_f8_dirty_words[g_f8_dirty_count++] = static_cast<std::uint16_t>(word_idx);
        } else {
            g_f8_dirty_overflow = true;
        }
    }
}

struct GXCmdQueueItem {
    std::uint32_t sort_key; // +0x00: [31:28] layer, [27:22] stage, [21:16] group, [15:0] seq
    std::uint32_t pad04;    // +0x04
    u8* stream;             // +0x08: bytecode packet stream
    std::uint8_t flag10;    // +0x10
    std::uint8_t flag11;    // +0x11: 1 = pre-pass hoisted item
    std::uint8_t pad12[6];  // +0x12..0x17
};
static_assert(sizeof(GXCmdQueueItem) == 24u, "GXCmdQueueItem stride must be 24 bytes");

struct ScenePassParams {
    void* field00;          // +0x00 <- self+0x38
    void* field08;          // +0x08 <- self+0x48
    std::uint32_t arg2;     // +0x10 <- edx
    std::uint32_t tail_lo;  // +0x14 <- low 32 of self+0xe0
    std::uint32_t tail_hi;  // +0x18 <- high 32 of self+0xe0
    std::uint32_t pad1c;    // +0x1c
};
static_assert(sizeof(ScenePassParams) == 32u);

struct ParTask29487b0Functor {
    std::uintptr_t vtbl;    // +0x00: VMA(0x52e9d80) + 0x10
    u8* pass_obj;           // +0x08: self (rbx)
    ScenePassParams* params;// +0x10: &params (r12)
    void* queue_ctx;        // +0x18: r15
};
static_assert(sizeof(ParTask29487b0Functor) == 32u);

struct ParTaskRange {
    std::int32_t start;
    std::int32_t end;
    std::int32_t grain;
};
static_assert(sizeof(ParTaskRange) == 12u);

[[gnu::always_inline]] inline std::uint32_t ActiveGxWorkerCount() noexcept {
    if (!NativeOptActive()) {
        return 6u;
    }
    auto* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
    if (!gx_dev) {
        return 6u;
    }
    const std::uint32_t raw = *reinterpret_cast<const std::uint32_t*>(gx_dev + 0x280);
    return std::clamp(raw, 6u, kMaxExpandedWorkers);
}

using AllocAlignedFn = void*(PS4_SYSV_ABI*)(void* alloc, std::size_t bytes, std::size_t align);
using FreeFn = void(PS4_SYSV_ABI*)(void* alloc, void* ptr);

[[gnu::always_inline]] inline void* CallAllocAligned(void* alloc, std::size_t bytes,
                                                     std::size_t align) noexcept {
    auto* vtbl = *reinterpret_cast<void** const*>(alloc);
    return reinterpret_cast<AllocAlignedFn>(vtbl[0x58 / 8])(alloc, bytes, align);
}

[[gnu::always_inline]] inline void CallFree(void* alloc, void* ptr) noexcept {
    auto* vtbl = *reinterpret_cast<void** const*>(alloc);
    reinterpret_cast<FreeFn>(vtbl[0x70 / 8])(alloc, ptr);
}

[[gnu::always_inline]] inline std::uint8_t ExecCmdInline(u8* self, u8* render_ctx,
                                                         std::uint32_t op,
                                                         const void* payload) noexcept {
    const auto* p8 = static_cast<const u8*>(payload);
    switch (op) {
    case 1u: {
        const auto* p16 = reinterpret_cast<const std::uint16_t*>(payload);
        *reinterpret_cast<std::uint32_t*>(render_ctx + 0x110) = static_cast<std::uint32_t>(p16[0]);
        *reinterpret_cast<std::uint32_t*>(render_ctx + 0x114) = static_cast<std::uint32_t>(p16[1]);
        return 1u;
    }
    case 2u: {
        void* cam_dst = render_ctx + 0x660;
        using UnpackCamFn = void(PS4_SYSV_ABI*)(const void*, void*);
        using SetCamFn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<UnpackCamFn>(0x0ec6e80ULL)(payload, cam_dst);
        ResolveFn<SetCamFn>(0x2192d20ULL)(render_ctx + 0x440, cam_dst);
        ResolveFn<SetCamFn>(0x2290dd0ULL)(render_ctx, cam_dst);
        return 1u;
    }
    case 3u: {
        void* obj = *reinterpret_cast<void* const*>(p8);
        auto* vtbl = *reinterpret_cast<void** const*>(obj);
        void* const fn = vtbl[0];
        if (NativeOptActive() &&
            reinterpret_cast<std::uintptr_t>(fn) == ResolveVma(0x2250690ULL)) {
            GameEngine_SingleModelDraw_Op3(static_cast<u8*>(obj), render_ctx, p8 + 8);
            return 1u;
        }
        using CmdObjFn = void(PS4_SYSV_ABI*)(void*, u8*, const void*);
        reinterpret_cast<CmdObjFn>(fn)(obj, render_ctx, p8 + 8);
        return 1u;
    }
    case 4u: {
        using DirectCmdFn = void(PS4_SYSV_ABI*)(u8*, void*, void*);
        auto fn = *reinterpret_cast<const DirectCmdFn*>(p8);
        void* arg1 = *reinterpret_cast<void* const*>(p8 + 8);
        void* arg2 = *reinterpret_cast<void* const*>(p8 + 16);
        fn(render_ctx, arg1, arg2);
        return 1u;
    }
    case 0xF8u: {
        u8* mgr = *reinterpret_cast<u8**>(self + 0x20);
        const std::uint32_t layer = *reinterpret_cast<const std::uint32_t*>(render_ctx + 0x110);
        const std::uint32_t stage = *reinterpret_cast<const std::uint32_t*>(render_ctx + 0x114);
        const std::uint32_t group = *reinterpret_cast<const std::uint32_t*>(render_ctx + 0x118);
        const std::uint32_t seq = *reinterpret_cast<const std::uint16_t*>(render_ctx + 0x11c);
        const std::uint32_t packed =
            (layer << 28u) | ((stage & 0x3Fu) << 22u) | ((group & 0x3Fu) << 16u) | seq;
        GameEngine_GXDrawBucketMap_EnsureKey(mgr, packed, render_ctx);
        return 1u;
    }
    default:
        return 0u;
    }
}

struct Cmd294Slot {
    std::atomic<std::uint64_t> tag{0ULL};
    std::atomic<std::uint64_t> cycles{0ULL};
    std::atomic<std::uint64_t> calls{0ULL};
};

alignas(64) std::array<Cmd294Slot, Cmd294XRaySnapshot::kMaxRows> g_cmd294_slots{};
std::atomic<std::uint32_t> g_cmd294_seed{0u};

inline std::uint64_t MakeCmd294Tag(std::uint64_t kind_hi, const void* fn_ptr) noexcept {
    const auto addr = reinterpret_cast<std::uintptr_t>(fn_ptr);
    const std::uintptr_t base = g_ge_image_base;
    const std::uint64_t off =
        (base != 0u && addr >= base && (addr - base) < 0x08000000ULL)
            ? static_cast<std::uint64_t>(addr - base)
            : (static_cast<std::uint64_t>(addr) & 0x00FFFFFFFFFFFFFFULL);
    return (kind_hi << 56u) | off;
}

inline void RecordCmd294SampleRaw(std::uint64_t tag, std::uint64_t est_cyc,
                                    std::uint64_t est_calls) noexcept {
    constexpr std::size_t kTableSlots = Cmd294XRaySnapshot::kMaxRows - 1u; // last slot reserved for overflow
    std::size_t h = static_cast<std::size_t>((tag ^ (tag >> 13u) ^ (tag >> 29u)) % kTableSlots);
    for (std::size_t probe = 0; probe < 32u; ++probe) {
        auto& s = g_cmd294_slots[(h + probe) % kTableSlots];
        std::uint64_t cur = s.tag.load(std::memory_order_relaxed);
        if (cur == tag) {
            s.cycles.fetch_add(est_cyc, std::memory_order_relaxed);
            s.calls.fetch_add(est_calls, std::memory_order_relaxed);
            return;
        }
        if (cur == 0ULL) {
            if (s.tag.compare_exchange_strong(cur, tag, std::memory_order_relaxed)) {
                s.cycles.fetch_add(est_cyc, std::memory_order_relaxed);
                s.calls.fetch_add(est_calls, std::memory_order_relaxed);
                return;
            }
            if (cur == tag) {
                s.cycles.fetch_add(est_cyc, std::memory_order_relaxed);
                s.calls.fetch_add(est_calls, std::memory_order_relaxed);
                return;
            }
        }
    }
    auto& ov = g_cmd294_slots[kTableSlots];
    ov.tag.store(0xFFULL << 56u, std::memory_order_relaxed);
    ov.cycles.fetch_add(est_cyc, std::memory_order_relaxed);
    ov.calls.fetch_add(est_calls, std::memory_order_relaxed);
}

inline void RecordCmd294Sample(std::uint64_t tag, std::uint64_t dt_cycles) noexcept {
    RecordCmd294SampleRaw(tag, dt_cycles << 3u, 8ULL);
}

[[gnu::always_inline]] inline std::uint8_t ExecCmdSubInline(u8* self, u8* render_ctx,
                                                            std::uint32_t op,
                                                            const void* payload) noexcept {
    if (op == 8u) {
        return 1u;
    }
    if (op == 7u) {
        using UnpackCamFn = void(PS4_SYSV_ABI*)(const void*, void*);
        using BuildFrustumFn = void(PS4_SYSV_ABI*)(void*, void*);
        void* cam_dst = render_ctx + 0x1150;
        void* frustum_dst = render_ctx + 0x11e0;
        ResolveFn<UnpackCamFn>(0x0ec6e80ULL)(payload, cam_dst);
        ResolveFn<BuildFrustumFn>(0x2291c30ULL)(frustum_dst, cam_dst);
        *reinterpret_cast<void**>(render_ctx + 0x3f0) = frustum_dst;
        return 1u;
    }
    if (op == 6u) {
        using Op6Fn = void(PS4_SYSV_ABI*)(u8*, const void*);
        ResolveFn<Op6Fn>(0x22d46b0ULL)(render_ctx, payload);
        return 1u;
    }
    return ExecCmdInline(self, render_ctx, op & 0xFFu, payload);
}

[[gnu::always_inline]] inline std::uint8_t ExecCmdInlineSampled(u8* self, u8* render_ctx,
                                                                std::uint32_t op,
                                                                const void* payload,
                                                                bool is_sub) noexcept {
    if (op == 1u || (is_sub && op == 8u)) {
        return is_sub ? ExecCmdSubInline(self, render_ctx, op, payload)
                      : ExecCmdInline(self, render_ctx, op, payload);
    }
    std::uint64_t tag = 0ULL;
    const auto* p8 = static_cast<const u8*>(payload);
    if (op == 2u) {
        tag = 0x02ULL << 56u;
    } else if (op == 3u) {
        void* obj = *reinterpret_cast<void* const*>(p8);
        auto* vtbl = *reinterpret_cast<void** const*>(obj);
        tag = MakeCmd294Tag(0x03ULL, vtbl[0]);
    } else if (op == 4u) {
        void* fn = *reinterpret_cast<void* const*>(p8);
        tag = MakeCmd294Tag(0x04ULL, fn);
    } else if (is_sub && op == 6u) {
        tag = 0x06ULL << 56u;
    } else if (is_sub && op == 7u) {
        tag = 0x07ULL << 56u;
    } else if (op == 0xF8u) {
        tag = 0xF8ULL << 56u;
    } else {
        return 0u;
    }
    const std::uint64_t t0 = __rdtsc();
    const std::uint8_t r = is_sub ? ExecCmdSubInline(self, render_ctx, op, payload)
                                  : ExecCmdInline(self, render_ctx, op, payload);
    const std::uint64_t t1 = __rdtsc();
    if (t1 >= t0) {
        RecordCmd294Sample(tag, t1 - t0);
    }
    return r;
}

// Compile-time static template for `sub_225d410` 0x1b0-byte instanced draw parameter block
// (`[rbp - 0x1e0 .. rbp - 0x31]`), verified byte-for-byte against eboot.bin 0x225dc18..0x225de64.
struct alignas(16) InstDrawParamBlock {
    u8 bytes[0x1b0];
};

inline void PutU32(u8* dst, std::size_t off, std::uint32_t v) noexcept {
    std::memcpy(dst + off, &v, sizeof(v));
}

inline const InstDrawParamBlock& GetInstDrawParamTemplate() noexcept {
    static const InstDrawParamBlock kTmpl = []() noexcept {
        InstDrawParamBlock b{};
        constexpr std::uint32_t kOne = 0x3f800000u;
        constexpr std::uint32_t kNeg100 = 0xc2c80000u;
        constexpr std::uint32_t kPos100 = 0x42c80000u;
        constexpr std::uint32_t kAll1 = 0xFFFFFFFFu;
        PutU32(b.bytes, 0x010, kOne); PutU32(b.bytes, 0x014, kOne);
        PutU32(b.bytes, 0x020, kOne); PutU32(b.bytes, 0x024, kOne);
        PutU32(b.bytes, 0x030, kOne); PutU32(b.bytes, 0x034, kOne);
        PutU32(b.bytes, 0x040, kOne); PutU32(b.bytes, 0x044, kOne);
        PutU32(b.bytes, 0x060, kOne); PutU32(b.bytes, 0x064, kOne);
        PutU32(b.bytes, 0x068, kOne); PutU32(b.bytes, 0x06c, kOne);
        PutU32(b.bytes, 0x070, kAll1); PutU32(b.bytes, 0x074, kAll1);
        PutU32(b.bytes, 0x098, kNeg100); PutU32(b.bytes, 0x09c, kNeg100); PutU32(b.bytes, 0x0a0, kNeg100);
        PutU32(b.bytes, 0x0a4, kPos100); PutU32(b.bytes, 0x0a8, kPos100); PutU32(b.bytes, 0x0ac, kPos100);
        b.bytes[0x0b0] = 0xFFu;
        PutU32(b.bytes, 0x0d4, kAll1);
        PutU32(b.bytes, 0x0dc, kAll1);
        PutU32(b.bytes, 0x0e0, kAll1); PutU32(b.bytes, 0x0e4, kAll1);
        PutU32(b.bytes, 0x0e8, kAll1); PutU32(b.bytes, 0x0ec, kAll1);
        PutU32(b.bytes, 0x0f0, kOne); PutU32(b.bytes, 0x0f4, kOne);
        PutU32(b.bytes, 0x0f8, kOne); PutU32(b.bytes, 0x0fc, kOne);
        PutU32(b.bytes, 0x160, kOne); PutU32(b.bytes, 0x164, kOne);
        return b;
    }();
    return kTmpl;
}

// Exact inline Dinkumware Park-Miller hash + nested std::unordered_map<u32, std::unordered_map<u32, T*>>
// lookup replacing PS4's 2..4x PLT libc `ldiv(k ^ 0xdeadbeef, 127773)` calls per instance/draw.
[[gnu::always_inline]] inline std::uint64_t DinkumwareHashU32(std::uint32_t key) noexcept {
    const std::uint64_t x = static_cast<std::uint64_t>(key) ^ 0xdeadbeefULL;
    const std::int64_t q = static_cast<std::int64_t>(x / 127773ULL);
    const std::int64_t r = static_cast<std::int64_t>(x - static_cast<std::uint64_t>(q) * 127773ULL);
    const std::int64_t d = r * 16807LL - q * 2836LL;
    return (d >= 0) ? static_cast<std::uint64_t>(d)
                    : static_cast<std::uint64_t>(d + 0x7fffffffffffffffLL);
}

[[gnu::always_inline]] inline u8* DinkumwareBucketFind(const u8* map_base, std::uint32_t key) noexcept {
    const std::uint64_t mask = *reinterpret_cast<const std::uint64_t*>(map_base + 0x40);
    const std::uint64_t maxidx = *reinterpret_cast<const std::uint64_t*>(map_base + 0x48);
    std::uint64_t b = DinkumwareHashU32(key) & mask;
    if (b >= maxidx) {
        b += ~(mask >> 1u);
    }
    const u8* const head = *reinterpret_cast<const u8* const*>(map_base + 0x00);
    const u8* const vec = *reinterpret_cast<const u8* const*>(map_base + 0x20);
    const std::size_t off = static_cast<std::size_t>(b) * 48u;
    const u8* node = *reinterpret_cast<const u8* const*>(vec + off + 0x10);
    if (node == head) {
        return nullptr;
    }
    const u8* const last = *reinterpret_cast<const u8* const*>(vec + off + 0x28);
    const u8* const end_node = *reinterpret_cast<const u8* const*>(last);
    while (node != end_node) {
        const std::uint32_t nk = *reinterpret_cast<const std::uint32_t*>(node + 0x10);
        if (nk < key) {
            node = *reinterpret_cast<const u8* const*>(node);
            continue;
        }
        if (nk == key) {
            return *reinterpret_cast<u8* const*>(node + 0x18);
        }
        break;
    }
    return nullptr;
}

template <std::size_t kOuterOff, std::size_t kFallbackOff>
[[gnu::always_inline]] inline void* NestedBankLookupImpl(u8* host,
                                                         const std::uint32_t* key_pair) noexcept {
    std::uint32_t k0 = key_pair[0];
    std::uint32_t k1 = key_pair[1];
    if (k0 == 0xFFFFFFFFu && k1 == 0xFFFFFFFFu) {
        k0 = 1u;
        k1 = 0u;
    }
    const u8* const outer_map = host + kOuterOff;
    if (const u8* inner = DinkumwareBucketFind(outer_map, k0)) {
        if (void* val = DinkumwareBucketFind(inner + 0x08, k1)) {
            return val;
        }
    }
    if (k0 != 1u || k1 != 0u) {
        if (const u8* def_inner = DinkumwareBucketFind(outer_map, 1u)) {
            if (void* val = DinkumwareBucketFind(def_inner + 0x08, 0u)) {
                return val;
            }
        }
    }
    return host + kFallbackOff;
}

[[gnu::always_inline]] inline void MarkGnmResourceUsage(u8* res, std::uint64_t bits) noexcept {
    if (res == nullptr) {
        return;
    }
    const std::uint64_t cur = *reinterpret_cast<const std::uint32_t*>(res + 0x44);
    if ((cur & bits) != bits) {
        __atomic_fetch_or(reinterpret_cast<std::uint64_t*>(res + 0x44), bits, __ATOMIC_RELAXED);
    }
}

// Inline Park-Miller hash + Dinkumware bucket find for uint64_t keys (`0x00e2e460`, zero ldiv).
[[gnu::always_inline]] constexpr std::uint64_t DinkumwareHashU64(std::uint64_t key) noexcept {
    const std::uint64_t x = (key & 0x7fffffffffffffffULL) ^ 0xdeadbeefULL;
    const std::int64_t q = static_cast<std::int64_t>(x / 127773ULL);
    const std::int64_t r = static_cast<std::int64_t>(x - static_cast<std::uint64_t>(q) * 127773ULL);
    const std::int64_t d = r * 16807LL - q * 2836LL;
    return (d >= 0) ? static_cast<std::uint64_t>(d)
                    : static_cast<std::uint64_t>(d + 0x7fffffffffffffffLL);
}

[[gnu::always_inline]] inline const u8* DinkumwareBucketFindU64Node(const u8* map_base,
                                                                    std::uint64_t key,
                                                                    std::uint64_t h) noexcept {
    const std::uint64_t mask = *reinterpret_cast<const std::uint64_t*>(map_base + 0x40);
    const std::uint64_t maxidx = *reinterpret_cast<const std::uint64_t*>(map_base + 0x48);
    std::uint64_t b = h & mask;
    if (b >= maxidx) {
        b += ~(mask >> 1u);
    }
    const u8* const head = *reinterpret_cast<const u8* const*>(map_base + 0x00);
    const u8* const vec = *reinterpret_cast<const u8* const*>(map_base + 0x20);
    const std::size_t off = static_cast<std::size_t>(b) * 48u;
    const u8* node = *reinterpret_cast<const u8* const*>(vec + off + 0x10);
    if (node == head) {
        return nullptr;
    }
    const u8* const last = *reinterpret_cast<const u8* const*>(vec + off + 0x28);
    const u8* const end_node = *reinterpret_cast<const u8* const*>(last);
    while (node != end_node) {
        const std::uint64_t nk = *reinterpret_cast<const std::uint64_t*>(node + 0x10);
        if (nk < key) {
            node = *reinterpret_cast<const u8* const*>(node);
            continue;
        }
        if (nk == key) {
            return node;
        }
        break;
    }
    return nullptr;
}

[[gnu::always_inline]] inline void* EnvProbeMapLookupImpl(const u8* map_obj,
                                                          std::uint64_t key) noexcept {
    constexpr std::uint64_t kHashDefault1 = DinkumwareHashU64(0x0000000100000001ULL);
    constexpr std::uint64_t kHashDefault2 = DinkumwareHashU64(0xffffffffffffffffULL);
    const u8* const map_base = map_obj + 0x10;
    if (const u8* n = DinkumwareBucketFindU64Node(map_base, key, DinkumwareHashU64(key))) {
        return *reinterpret_cast<void* const*>(n + 0x18);
    }
    if (const u8* n = DinkumwareBucketFindU64Node(map_base, 0x0000000100000001ULL, kHashDefault1)) {
        return *reinterpret_cast<void* const*>(n + 0x18);
    }
    if (const u8* n = DinkumwareBucketFindU64Node(map_base, 0xffffffffffffffffULL, kHashDefault2)) {
        return *reinterpret_cast<void* const*>(n + 0x18);
    }
    const u8* const head = *reinterpret_cast<const u8* const*>(map_base);
    return *reinterpret_cast<void* const*>(head + 0x18);
}

// ============================================================================
// Batch 6 Helpers — Tiled Deferred Local Lights (`0x0ea4290/360/410`, `0x22b4660`)
// ============================================================================
struct DlPtrVec {
    std::uint64_t pad00;  // +0x00
    void** begin;         // +0x08
    void** end;           // +0x10
    void** cap;           // +0x18
    void* alloc;          // +0x20
};
static_assert(sizeof(DlPtrVec) == 0x28u);

struct TileLightGrid {
    std::uint64_t vtbl;      // +0x00
    void* elem_alloc;        // +0x08
    void* grid_alloc;        // +0x10
    std::uint64_t tile_cnt;  // +0x18
    DlPtrVec* tiles;         // +0x20
    std::uint32_t cols;      // +0x28
    std::uint32_t pad2c;     // +0x2c
};
static_assert(sizeof(TileLightGrid) == 0x30u);

struct FrustumPlaneSet {
    std::uint64_t vtbl;        // +0x00 (ResolveVma(0x52ea1f0) + 0x10)
    void* alloc;               // +0x08
    std::uint64_t plane_count; // +0x10
    __m128* planes;            // +0x18
};
static_assert(sizeof(FrustumPlaneSet) == 0x20u);

template <std::size_t kInlineCap>
struct SmallPtrVec {
    DlPtrVec vec;
    void* storage[kInlineCap];

    void Init(void* alloc) noexcept {
        vec.pad00 = 0ULL;
        vec.begin = storage;
        vec.end = storage;
        vec.cap = storage + kInlineCap;
        vec.alloc = alloc;
    }

    [[gnu::always_inline]] void Reset() noexcept {
        vec.end = vec.begin;
    }

    [[gnu::always_inline]] bool Empty() const noexcept {
        return vec.begin == vec.end;
    }

    [[gnu::always_inline]] void Push(void* p) noexcept {
        if (vec.end == vec.cap) [[unlikely]] {
            Grow();
        }
        *vec.end++ = p;
    }

    void Grow() noexcept {
        const std::size_t cur = static_cast<std::size_t>(vec.end - vec.begin);
        const std::size_t next = (cur < kInlineCap) ? (kInlineCap * 2u) : (cur * 2u);
        auto** nbuf = static_cast<void**>(CallAllocAligned(vec.alloc, next * sizeof(void*), 8u));
        if (cur > 0u) {
            std::memcpy(nbuf, vec.begin, cur * sizeof(void*));
        }
        if (vec.begin != storage && vec.begin != nullptr) {
            CallFree(vec.alloc, vec.begin);
        }
        vec.begin = nbuf;
        vec.end = nbuf + cur;
        vec.cap = nbuf + next;
    }

    void Destroy() noexcept {
        if (vec.begin != storage && vec.begin != nullptr) {
            CallFree(vec.alloc, vec.begin);
        }
        vec.begin = nullptr;
        vec.end = nullptr;
        vec.cap = nullptr;
    }
};

[[gnu::always_inline]] inline void DlPtrVecPush(DlPtrVec& v, void* item) noexcept {
    if (v.end == v.cap) [[unlikely]] {
        const std::size_t cur = static_cast<std::size_t>(v.end - v.begin);
        std::size_t next = cur + (cur >> 1u);
        if (next < cur + 1u) {
            next = cur + 1u;
        }
        if (next < 4u) {
            next = 4u;
        }
        auto** nbuf = static_cast<void**>(CallAllocAligned(v.alloc, next * sizeof(void*), 8u));
        if (cur > 0u && v.begin != nullptr) {
            std::memcpy(nbuf, v.begin, cur * sizeof(void*));
        }
        if (v.begin != nullptr) {
            CallFree(v.alloc, v.begin);
        }
        v.begin = nbuf;
        v.end = nbuf + cur;
        v.cap = nbuf + next;
    }
    *v.end++ = item;
}

[[gnu::always_inline]] inline __m128 MakeNormalizedPlane(float nx, float ny, float nz) noexcept {
    const float len_sq = nx * nx + ny * ny + nz * nz;
    if (len_sq > 0.0f) [[likely]] {
        const float inv = 1.0f / std::sqrt(len_sq);
        return _mm_setr_ps(nx * inv, ny * inv, nz * inv, 0.0f);
    }
    return _mm_setzero_ps();
}

// Exact BAC-CAB diagonal tile bevel plane matching sub_0ea4410 lines 616..850:
//   n = normalize(cross(r, cross((sx, sy, 0), r))) = normalize(d * dot(r,r) - r * dot(r,d))
[[gnu::always_inline]] inline __m128 MakeCornerBevelPlane(float rx, float ry, float sx,
                                                          float sy) noexcept {
    const float rr = rx * rx + ry * ry + 1.0f;
    const float rd = sx * rx + sy * ry;
    return MakeNormalizedPlane(sx * rr - rx * rd, sy * rr - ry * rd, -rd);
}

// Compute exact transpose(inv(M)) for a 4x4 row-major matrix M (matches sub_22b4660 L26..L165).
[[gnu::always_inline]] inline void InvertMatrix4x4Transpose(const float* m,
                                                            __m128 out[4]) noexcept {
    const float m00 = m[0], m01 = m[1], m02 = m[2], m03 = m[3];
    const float m10 = m[4], m11 = m[5], m12 = m[6], m13 = m[7];
    const float m20 = m[8], m21 = m[9], m22 = m[10], m23 = m[11];
    const float m30 = m[12], m31 = m[13], m32 = m[14], m33 = m[15];

    const float s0 = m00 * m11 - m10 * m01;
    const float s1 = m00 * m12 - m10 * m02;
    const float s2 = m00 * m13 - m10 * m03;
    const float s3 = m01 * m12 - m11 * m02;
    const float s4 = m01 * m13 - m11 * m03;
    const float s5 = m02 * m13 - m12 * m03;

    const float c5 = m22 * m33 - m32 * m23;
    const float c4 = m21 * m33 - m31 * m23;
    const float c3 = m21 * m32 - m31 * m22;
    const float c2 = m20 * m33 - m30 * m23;
    const float c1 = m20 * m32 - m30 * m22;
    const float c0 = m20 * m31 - m30 * m21;

    const float det = s0 * c5 - s1 * c4 + s2 * c3 + s3 * c2 - s4 * c1 + s5 * c0;
    const float inv_det = 1.0f / det;

    // inv(M) rows are i0..i3; transpose(inv(M)) stores inv(M)'s columns as out[0..3].
    const float i00 = ( m11 * c5 - m12 * c4 + m13 * c3) * inv_det;
    const float i01 = (-m01 * c5 + m02 * c4 - m03 * c3) * inv_det;
    const float i02 = ( m31 * s5 - m32 * s4 + m33 * s3) * inv_det;
    const float i03 = (-m21 * s5 + m22 * s4 - m23 * s3) * inv_det;

    const float i10 = (-m10 * c5 + m12 * c2 - m13 * c1) * inv_det;
    const float i11 = ( m00 * c5 - m02 * c2 + m03 * c1) * inv_det;
    const float i12 = (-m30 * s5 + m32 * s2 - m33 * s1) * inv_det;
    const float i13 = ( m20 * s5 - m22 * s2 + m23 * s1) * inv_det;

    const float i20 = ( m10 * c4 - m11 * c2 + m13 * c0) * inv_det;
    const float i21 = (-m00 * c4 + m01 * c2 - m03 * c0) * inv_det;
    const float i22 = ( m30 * s4 - m31 * s2 + m33 * s0) * inv_det;
    const float i23 = (-m20 * s4 + m21 * s2 - m23 * s0) * inv_det;

    const float i30 = (-m10 * c3 + m11 * c1 - m12 * c0) * inv_det;
    const float i31 = ( m00 * c3 - m01 * c1 + m02 * c0) * inv_det;
    const float i32 = (-m30 * s3 + m31 * s1 - m32 * s0) * inv_det;
    const float i33 = ( m20 * s3 - m21 * s1 + m22 * s0) * inv_det;

    out[0] = _mm_setr_ps(i00, i10, i20, i30);
    out[1] = _mm_setr_ps(i01, i11, i21, i31);
    out[2] = _mm_setr_ps(i02, i12, i22, i32);
    out[3] = _mm_setr_ps(i03, i13, i23, i33);
}

struct TileFrustumParams {
    std::uint32_t proj_type;
    std::int32_t full_w;
    std::int32_t full_h;
    float tan_top;
    float tan_left;
    float tan_right;
    float x_span;
    float y_span;
    float inv_full_w;
    float inv_full_h;
};

[[gnu::always_inline]] inline void ComputeTileFrustumParams(u8* cam,
                                                            TileFrustumParams& p) noexcept {
    p.proj_type = *reinterpret_cast<const std::uint32_t*>(cam + 0x70);
    const std::int32_t pad = *reinterpret_cast<const std::int32_t*>(cam + 0x78);
    p.full_w = *reinterpret_cast<const std::int32_t*>(cam + 0x7c) + pad * 2;
    p.full_h = *reinterpret_cast<const std::int32_t*>(cam + 0x80) + pad * 2;
    p.inv_full_w = 1.0f / static_cast<float>(static_cast<std::uint32_t>(p.full_w));
    p.inv_full_h = 1.0f / static_cast<float>(static_cast<std::uint32_t>(p.full_h));

    if (p.proj_type >= 2u) {
        float out_top = 0.0f, out_bot = 0.0f, out_left = 0.0f, out_right = 0.0f;
        using TileTanFn = void(PS4_SYSV_ABI*)(u8*, float*, float*, float*, float*);
        ResolveFn<TileTanFn>(0x21aa950ULL)(cam, &out_top, &out_bot, &out_left, &out_right);
        p.tan_top = out_top;
        p.tan_left = out_left;
        p.tan_right = out_right;
        p.x_span = out_top - out_bot;
        p.y_span = out_right - out_left;
    } else {
        const float fov_y = *reinterpret_cast<const float*>(cam + 0x50);
        const float tan_y = std::tan(fov_y * 0.5f);
        float aspect = *reinterpret_cast<const float*>(cam + 0x64);
        if (aspect == 0.0f) {
            const std::uint32_t w = *reinterpret_cast<const std::uint32_t*>(cam + 0x5c);
            const std::uint32_t h = *reinterpret_cast<const std::uint32_t*>(cam + 0x60);
            aspect = static_cast<float>(w) / static_cast<float>(h);
        }
        const float tan_x = tan_y * aspect;
        p.tan_top = tan_y;
        p.tan_left = -tan_x;
        p.tan_right = tan_x;
        p.x_span = tan_x * 2.0f;
        p.y_span = tan_y * 2.0f;
    }
}

[[gnu::always_inline]] inline void BuildRowPlanes(const TileFrustumParams& p, std::int32_t y0,
                                                  std::int32_t y1, float& y_top, float& y_bot,
                                                  __m128 planes[8]) noexcept {
    y_top = p.tan_top - (p.y_span * static_cast<float>(y0)) * p.inv_full_h;
    y_bot = p.tan_top - (p.y_span * static_cast<float>(y1)) * p.inv_full_h;
    const float dx = p.tan_right - p.tan_left;
    // cross((L, yT, 1), (R, yT, 1)) = (0, R - L, -(R - L) * yT)
    planes[0] = MakeNormalizedPlane(0.0f, dx, -dx * y_top);
    // cross((R, yB, 1), (L, yB, 1)) = (0, L - R, (R - L) * yB)
    planes[1] = MakeNormalizedPlane(0.0f, -dx, dx * y_bot);
}

[[gnu::always_inline]] inline void BuildTilePlanes(const TileFrustumParams& p, std::int32_t x0,
                                                   std::int32_t x1, float y_top, float y_bot,
                                                   __m128 planes[8]) noexcept {
    const float x_left = p.tan_left + (p.x_span * static_cast<float>(x0)) * p.inv_full_w;
    const float x_right = p.tan_left + (p.x_span * static_cast<float>(x1)) * p.inv_full_w;
    const float dy = y_top - y_bot;
    // Plane 2: cross((xR, yT, 1), (xR, yB, 1)) = (yT - yB, 0, xR * (yB - yT))
    planes[2] = MakeNormalizedPlane(dy, 0.0f, -dy * x_right);
    // Plane 3: cross((xL, yB, 1), (xL, yT, 1)) = (yB - yT, 0, xL * (yT - yB))
    planes[3] = MakeNormalizedPlane(-dy, 0.0f, dy * x_left);
    // Planes 4..7: 4 corner diagonal bevel planes (exact BAC-CAB identity)
    planes[4] = MakeCornerBevelPlane(x_left, y_top, -1.0f, 1.0f);
    planes[5] = MakeCornerBevelPlane(x_right, y_top, 1.0f, 1.0f);
    planes[6] = MakeCornerBevelPlane(x_left, y_bot, -1.0f, -1.0f);
    planes[7] = MakeCornerBevelPlane(x_right, y_bot, 1.0f, -1.0f);
}

// Fast instanced-row filler for instances i >= 1 in hardware-instanced batches (`0x2254a10`).
// Proved from `0x0e4cf80` + full eboot scan: when `inst_buf != nullptr` and `g_GlobalMeshPassFlag_5540dd5 == 0`,
// `sub_21cfb30` only ever invokes `preHook(ctx, 0)`, so `fwd_res`, `sh_res[1..N-1]`, and `obj_res[1..N-1]`
// are never bound or read. Eliding those 3x(N-1) dead UpdateSubresource uploads, fwd_cb zero-fills,
// obj_cb 656B copies, and repeated 4x4 matrix inversions produces bit-identical `out_inst_row` & `out_bone_dst`.
[[gnu::always_inline]] inline void FillInstancedRowFast(
    std::uint32_t inst_idx, u8* draw_obj, u8* render_ctx, u8* pass_state, u8* item, u8* param,
    u8* out_inst_row, u8* out_bone_dst, __m128 inv_t[4], bool& inv_t_ready) noexcept {
    u8* const light_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
    u8* const env_mgr = *reinterpret_cast<u8**>(light_mgr + 0x6070);
    u8* const item_env = *reinterpret_cast<u8**>(item + 0xe0);
    u8* const d30 = *reinterpret_cast<u8**>(draw_obj + 0x30);

    const std::uint32_t param_mode = *reinterpret_cast<const std::uint32_t*>(param);
    if (param_mode <= 6u && ((0x71u >> param_mode) & 1u) != 0u) {
        alignas(16) __m128 sh[3];
        __m128 vec50 = _mm_set1_ps(1.0f);
        float val40 = 1.0f;

        if (env_mgr[0x1330] != 0u) {
            sh[0] = _mm_load_ps(reinterpret_cast<const float*>(env_mgr + 0x170));
            sh[1] = _mm_load_ps(reinterpret_cast<const float*>(env_mgr + 0x180));
            sh[2] = _mm_load_ps(reinterpret_cast<const float*>(env_mgr + 0x190));
        } else {
            u8* const bank_host = *reinterpret_cast<u8**>(light_mgr + 0x5880);
            const auto* k_a = reinterpret_cast<const std::uint32_t*>(item_env + 0x108);
            const auto* k_b = reinterpret_cast<const std::uint32_t*>(item_env + 0x110);
            const float blend_t = *reinterpret_cast<const float*>(item_env + 0x118);

            u8* cached_a = nullptr;
            u8* cached_b = nullptr;
            if (d30 != nullptr && d30[0x170] != 0u) {
                sh[0] = _mm_loadu_ps(reinterpret_cast<const float*>(d30 + 0x130));
                sh[1] = _mm_loadu_ps(reinterpret_cast<const float*>(d30 + 0x140));
                sh[2] = _mm_loadu_ps(reinterpret_cast<const float*>(d30 + 0x150));
                vec50 = _mm_set1_ps(*reinterpret_cast<const float*>(d30 + 0x16c));
            } else {
                cached_a = static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_a));
                cached_b = static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_b));
                const __m128 vt = _mm_set1_ps(blend_t);
                const __m128 a0 = _mm_load_ps(reinterpret_cast<const float*>(cached_a + 0x250));
                const __m128 a1 = _mm_load_ps(reinterpret_cast<const float*>(cached_a + 0x260));
                const __m128 a2 = _mm_load_ps(reinterpret_cast<const float*>(cached_a + 0x270));
                const __m128 b0 = _mm_load_ps(reinterpret_cast<const float*>(cached_b + 0x250));
                const __m128 b1 = _mm_load_ps(reinterpret_cast<const float*>(cached_b + 0x260));
                const __m128 b2 = _mm_load_ps(reinterpret_cast<const float*>(cached_b + 0x270));
                sh[0] = _mm_add_ps(a0, _mm_mul_ps(vt, _mm_sub_ps(b0, a0)));
                sh[1] = _mm_add_ps(a1, _mm_mul_ps(vt, _mm_sub_ps(b1, a1)));
                sh[2] = _mm_add_ps(a2, _mm_mul_ps(vt, _mm_sub_ps(b2, a2)));
            }

            constexpr float kEps = 1.1920928955078125e-7f;
            if (blend_t <= kEps) {
                u8* p = cached_a ? cached_a
                                 : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_a));
                val40 = *reinterpret_cast<const float*>(p + 0x280);
            } else if (blend_t >= 1.0f) {
                u8* p = cached_b ? cached_b
                                 : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_b));
                val40 = *reinterpret_cast<const float*>(p + 0x280);
            } else {
                u8* pa = cached_a ? cached_a
                                  : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_a));
                u8* pb = cached_b ? cached_b
                                  : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_b));
                const float fa = *reinterpret_cast<const float*>(pa + 0x280);
                const float fb = *reinterpret_cast<const float*>(pb + 0x280);
                val40 = fa + blend_t * (fb - fa);
            }
        }

        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x90), sh[0]);
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0xa0), sh[1]);
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0xb0), sh[2]);
        const __m128 ones = _mm_set1_ps(1.0f);
        const __m128 neg_ones = _mm_set1_ps(-1.0f);
        const __m128 c0 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(val40), _mm_add_ps(vec50, neg_ones)), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0xc0), c0);
    }

    if (d30 != nullptr) {
        if (d30[0xd1] != 0u) {
            u8* p178 = *reinterpret_cast<u8**>(param + 0x178);
            if (p178[0x256] != 0u || p178[0x24c] != 0u) {
                draw_obj[0x48] = 1u;
            }
            *reinterpret_cast<void**>(draw_obj + 0x40) = nullptr;
        } else {
            pass_state[0xf4] = 1u;
            draw_obj[0x48] = 0u;
            *reinterpret_cast<void**>(draw_obj + 0x40) = d30 + 0x98;
        }
    }

    __m128 vec430 = _mm_setzero_ps();
    if ((item_env[0xa4] & 2u) != 0u) {
        if (!inv_t_ready) {
            InvertMatrix4x4Transpose(reinterpret_cast<const float*>(render_ctx + 0x90), inv_t);
            inv_t_ready = true;
        }
        const __m128 v = _mm_loadu_ps(reinterpret_cast<const float*>(item_env + 0xf0));
        const __m128 vx = _mm_shuffle_ps(v, v, 0x00);
        const __m128 vy = _mm_shuffle_ps(v, v, 0x55);
        const __m128 vz = _mm_shuffle_ps(v, v, 0xaa);
        const __m128 vw = _mm_shuffle_ps(v, v, 0xff);
        vec430 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, inv_t[0]), _mm_mul_ps(vy, inv_t[1])),
                            _mm_add_ps(_mm_mul_ps(vz, inv_t[2]), _mm_mul_ps(vw, inv_t[3])));
    }

    u8* const skin = *reinterpret_cast<u8**>(item + 0x08);
    const float* skin_mat = nullptr;
    if (skin != nullptr) {
        u8* owner = *reinterpret_cast<u8**>(skin + 0xb0);
        if (owner[0x200] != 0u) {
            const std::int64_t slot = *reinterpret_cast<const std::int32_t*>(skin + 0x98);
            skin_mat = *reinterpret_cast<const float* const*>(skin + slot * 8 + 0x20);
        }
    }
    if (skin_mat != nullptr) {
        std::memcpy(out_inst_row + 0x00, skin_mat, 0x30u);
        if (out_bone_dst != nullptr) {
            *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x50) =
                inst_idx * (*reinterpret_cast<const std::uint32_t*>(skin + 0xa0));
        } else {
            *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x50) = 0u;
        }
    } else {
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x00), _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f));
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x10), _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f));
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x20), _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f));
        *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x50) = inst_idx;
    }
    _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x40), vec430);
    if (d30 != nullptr) {
        if (d30[0xd1] != 0u || d30[0xd0] != 0u) {
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x30),
                          _mm_setr_ps(1.0f, 1.0f, 0.0f, 0.0f));
        } else {
            std::memcpy(out_inst_row + 0x30, d30 + 0xc0, 0x10u);
        }
    }
    std::memcpy(out_inst_row + 0x70, item_env + 0xe0, 0x10u);
    std::memcpy(out_inst_row + 0x80, item_env + 0x14c, 0x10u);

    const std::uint32_t st1c = *reinterpret_cast<const std::uint32_t*>(pass_state + 0x1c);
    if ((st1c - 0x0fu) <= 1u) {
        if (light_mgr[0x5940] != 0u) {
            const std::uint64_t k = *reinterpret_cast<const std::uint64_t*>(item_env + 0x100);
            const std::uint32_t lo = static_cast<std::uint32_t>(k);
            const std::uint32_t hi = static_cast<std::uint32_t>(k >> 32u);
            u8* tbl = *reinterpret_cast<u8**>(light_mgr + static_cast<std::size_t>(lo) * 8u + 0x58a0);
            *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x60) =
                *reinterpret_cast<const std::uint32_t*>(tbl + static_cast<std::size_t>(hi) * 48u + 0x04);
        } else {
            u8* host = *reinterpret_cast<u8**>(light_mgr + 0x5880);
            u8* probe_map = *reinterpret_cast<u8**>(host + 0x978);
            const std::uint64_t pkey = *reinterpret_cast<const std::uint64_t*>(item_env + 0x108);
            u8* probe = static_cast<u8*>(EnvProbeMapLookupImpl(probe_map, pkey));
            *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x60) =
                *reinterpret_cast<const std::uint32_t*>(probe + 0x08);
        }
    } else {
        *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x60) = 0u;
    }

    if (out_bone_dst != nullptr && skin != nullptr) {
        const std::size_t nbytes =
            static_cast<std::size_t>(*reinterpret_cast<const std::uint32_t*>(skin + 0xa0)) * 48u;
        if (nbytes > 0u && skin_mat != nullptr) {
            std::memcpy(out_bone_dst, skin_mat, nbytes);
        }
    }
}

} // namespace

bool Cmd294XRayEnabled() noexcept {
    static const bool s_xray_log = []() noexcept -> bool {
        const char* cx = std::getenv("BB_CPU1_XRAY");
        return cx && cx[0] != '\0' && cx[0] != '0';
    }();
    return s_xray_log || DeepXRayEnabled();
}

Cmd294XRaySnapshot ConsumeCmd294XRaySnapshot() noexcept {
    Cmd294XRaySnapshot snap{};
    for (std::size_t i = 0; i < Cmd294XRaySnapshot::kMaxRows; ++i) {
        const std::uint64_t tag = g_cmd294_slots[i].tag.load(std::memory_order_relaxed);
        if (tag == 0ULL) {
            continue;
        }
        const std::uint64_t cyc = g_cmd294_slots[i].cycles.exchange(0ULL, std::memory_order_relaxed);
        const std::uint64_t cnt = g_cmd294_slots[i].calls.exchange(0ULL, std::memory_order_relaxed);
        if (cyc > 0ULL || cnt > 0ULL) {
            snap.rows[snap.count++] = {tag, cyc, cnt};
        }
    }
    std::sort(snap.rows.begin(), snap.rows.begin() + static_cast<std::ptrdiff_t>(snap.count),
              [](const Cmd294XRayRow& a, const Cmd294XRayRow& b) { return a.cycles > b.cycles; });
    return snap;
}

extern "C" {

// ============================================================================
// [1] 0x0ec4ec0 (474 B) — ScenePass_Execute (100% of AdhocDraw `Pass2293060`)
// ============================================================================
void PS4_SYSV_ABI GameEngine_ScenePass_Execute(u8* self, void** pp_ctx, std::uint32_t arg2) noexcept {
    if (Cmd294XRayEnabled()) {
        g_cmd294_seed.fetch_add(1u, std::memory_order_relaxed);
    }
    ScenePassParams params{};
    params.field00 = *reinterpret_cast<void**>(self + 0x38);
    params.field08 = *reinterpret_cast<void**>(self + 0x48);
    params.arg2 = arg2;
    std::memcpy(&params.tail_lo, self + 0xe0, 8u);

    void* ctx_arg = *pp_ctx;
    auto* vtbl = *reinterpret_cast<void** const*>(self);

    using GetQueueCtxFn = void*(PS4_SYSV_ABI*)(u8*);
    using BeginEndFn = void(PS4_SYSV_ABI*)(u8*, void*, ScenePassParams*);
    void* queue_ctx = reinterpret_cast<GetQueueCtxFn>(vtbl[0x68 / 8])(self);
    reinterpret_cast<BeginEndFn>(vtbl[0x50 / 8])(self, ctx_arg, &params);

    const bool skin_pass_guard = Vulkan::GpuSkinningEnabledGlobal();
    if (skin_pass_guard) [[unlikely]] {
        Vulkan::EnterScenePassExecuteGlobal();
    }

    using BoolVoidFn = std::uint8_t(PS4_SYSV_ABI*)();
    if (ResolveFn<BoolVoidFn>(0x227a400ULL)() != 0u) {
        ParTask29487b0Functor functor{};
        functor.vtbl = ResolveVma(0x52e9d80ULL) + 0x10ULL;
        functor.pass_obj = self;
        functor.params = &params;
        functor.queue_ctx = queue_ctx;

        auto* beg = *reinterpret_cast<u8* const*>(self + 0x18);
        auto* end = *reinterpret_cast<u8* const*>(self + 0x20);
        const std::uint32_t count =
            static_cast<std::uint32_t>(static_cast<std::uintptr_t>(end - beg) >> 3u);

        ParTaskRange range{0, static_cast<std::int32_t>(count), 1};
        const std::uint32_t max_w = *GuestPtr<const std::uint8_t>(0x513ad1aULL);

        using ParForFn = void(PS4_SYSV_ABI*)(void*, ParTaskRange*, std::uint32_t, std::uint32_t);
        ResolveFn<ParForFn>(0x21b6f10ULL)(&functor, &range, 0u, max_w);

        if (*GuestPtr<const std::uint8_t>(0x513ad1cULL) != 0u) {
            using PostParFn = void(PS4_SYSV_ABI*)(void*);
            ResolveFn<PostParFn>(0x228cf20ULL)(queue_ctx);
        }
    } else {
        alignas(16) u8 local_scope[0x80]{};
        using ScopeInitFn = void(PS4_SYSV_ABI*)(void*, void*);
        using ScopeFiniFn = void(PS4_SYSV_ABI*)(void*);
        ResolveFn<ScopeInitFn>(0x2289a70ULL)(local_scope, queue_ctx);

        vtbl = *reinterpret_cast<void** const*>(self);
        reinterpret_cast<BeginEndFn>(vtbl[0x60 / 8])(self, local_scope, &params);

        auto* cur = *reinterpret_cast<u8***>(self + 0x18);
        auto* end = *reinterpret_cast<u8***>(self + 0x20);
        for (; cur != end; ++cur) {
            u8* elem = *cur;
            auto* elem_vtbl = *reinterpret_cast<void** const*>(elem);
            reinterpret_cast<BeginEndFn>(elem_vtbl[0x40 / 8])(elem, local_scope, &params);
        }

        if (ResolveFn<BoolVoidFn>(0x227a400ULL)() == 0u &&
            ResolveFn<BoolVoidFn>(0x227a420ULL)() != 0u) {
            u8* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
            using Flush1Fn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t);
            using Flush2Fn = void(PS4_SYSV_ABI*)(void*);
            ResolveFn<Flush1Fn>(0x21b8670ULL)(gx_dev + 0x278, 0u, 0u);
            ResolveFn<Flush2Fn>(0x21b8710ULL)(gx_dev + 0x278);
        }
        ResolveFn<ScopeFiniFn>(0x2289af0ULL)(local_scope);
    }

    // All parallel scene pass workers (CSM `sub_229cb70`, Main Scene `sub_2297000`, Local Shadows)
    // have joined; seal the frame's GPU Skinning snapshot strictly BEFORE `vtbl[0x58/8]` submits
    // `queue_ctx` to CPU 2 (`sub_ec6f80`).
    if (skin_pass_guard) [[unlikely]] {
        (void)Vulkan::LeaveScenePassExecuteAndSealIfPendingGlobal();
    }

    vtbl = *reinterpret_cast<void** const*>(self);
    reinterpret_cast<BeginEndFn>(vtbl[0x58 / 8])(self, ctx_arg, &params);
}

// ============================================================================
// [2] 0x0ec7470 (677 B) — GXCmdQueue_ReplayRange (hot bytecode stream executor)
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXCmdQueue_ReplayRange(u8* self, u8* render_ctx, std::uint32_t start,
                                                 std::uint32_t end, std::uint32_t flags) noexcept {
    alignas(8) std::uint64_t replay_state[3]{0ULL, 0ULL, 0ULL};

    const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(self + 0x10);
    const std::uint32_t limit = (count < end) ? count : end;
    if (limit <= start) {
        return;
    }

    const bool has_flag1 = (flags & 1u) != 0u;
    const bool has_flag2 = (flags & 2u) != 0u;
    const bool opt = NativeOptActive();

    using PrepItemFn = void(PS4_SYSV_ABI*)(u8*, u8*, void*, std::uint32_t, std::uint32_t);
    using ExecCmdFn = void(PS4_SYSV_ABI*)(u8*, u8*, std::uint32_t, const void*, std::size_t);

    auto* const cached_vtbl = *reinterpret_cast<void** const*>(self);
    const auto cached_prep = reinterpret_cast<PrepItemFn>(cached_vtbl[0x30 / 8]);
    const auto cached_exec = reinterpret_cast<ExecCmdFn>(cached_vtbl[0x28 / 8]);
    const auto* const cached_items = *reinterpret_cast<const GXCmdQueueItem* const*>(self + 0x08);
    const auto exec_vma = reinterpret_cast<std::uintptr_t>(cached_exec);
    const bool direct_base_exec = opt && (exec_vma == ResolveVma(0x0ec7c90ULL));
    const bool direct_sub_exec = opt && (exec_vma == ResolveVma(0x22d1990ULL));
    const bool direct_exec = direct_base_exec || direct_sub_exec;
    const bool fast_prep_22d1600 =
        opt && (reinterpret_cast<std::uintptr_t>(cached_prep) == ResolveVma(0x22d1600ULL));
    const bool xray_on = direct_exec && Cmd294XRayEnabled();
    const std::uint32_t sample_seed = xray_on ? g_cmd294_seed.load(std::memory_order_relaxed) : 0u;
    const bool sample_call = xray_on && (((start ^ sample_seed) & 7u) == 0u);
    const std::uint64_t call_t0 = sample_call ? __rdtsc() : 0ULL;

    if (has_flag1) {
        for (std::uint32_t idx = start; idx < limit; ++idx) {
            const auto* items =
                opt ? cached_items : *reinterpret_cast<const GXCmdQueueItem* const*>(self + 0x08);
            const GXCmdQueueItem& item = items[idx];
            if (item.flag11 == 0u && !has_flag2) {
                continue;
            }
            const bool sample = xray_on && (((idx ^ sample_seed) & 7u) == 0u);
            const u8* p = item.stream;
            const bool need_prep =
                !fast_prep_22d1600 ||
                (item.flag11 == 0u &&
                 (item.sort_key & 0xFFFF0000u) != static_cast<std::uint32_t>(replay_state[0]));
            if (need_prep) {
                const auto prep_fn =
                    opt ? cached_prep
                        : reinterpret_cast<PrepItemFn>((*reinterpret_cast<void** const*>(self))[0x30 / 8]);
                if (sample) {
                    const std::uint64_t t0 = __rdtsc();
                    prep_fn(self, render_ctx, replay_state, item.sort_key, item.flag11);
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) {
                        RecordCmd294Sample(0x01ULL << 56u, t1 - t0);
                    }
                } else {
                    prep_fn(self, render_ctx, replay_state, item.sort_key, item.flag11);
                }
            }

            const std::uint32_t sk = item.sort_key;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x110) = sk >> 28u;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x114) = (sk >> 22u) & 0x3Fu;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x118) = (sk >> 16u) & 0x3Fu;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x11c) = sk & 0xFFFFu;

            for (;;) {
                const std::uint8_t op = p[0];
                if (op == 0xFFu) {
                    break;
                }
                if (op == 0xFEu) {
                    std::memcpy(&p, p + 4u + p[1], sizeof(p));
                    continue;
                }
                const std::uint16_t pkt_len = *reinterpret_cast<const std::uint16_t*>(p + 2);
                const std::size_t pad = p[1];
                const std::size_t payload_len =
                    (static_cast<std::size_t>(pkt_len) - 4u) - pad;
                const void* payload = (payload_len != 0u) ? (p + 4u + pad) : nullptr;
                if (direct_exec) {
                    if (sample) {
                        ExecCmdInlineSampled(self, render_ctx, op, payload, direct_sub_exec);
                    } else if (direct_sub_exec) {
                        ExecCmdSubInline(self, render_ctx, op, payload);
                    } else {
                        ExecCmdInline(self, render_ctx, op, payload);
                    }
                } else {
                    const auto exec_fn =
                        opt ? cached_exec
                            : reinterpret_cast<ExecCmdFn>(
                                  (*reinterpret_cast<void** const*>(self))[0x28 / 8]);
                    exec_fn(self, render_ctx, op, payload, payload_len);
                }
                p += pkt_len;
            }
        }
    } else {
        if (!has_flag2) {
            return;
        }
        for (std::uint32_t idx = start; idx < limit; ++idx) {
            const auto* items =
                opt ? cached_items : *reinterpret_cast<const GXCmdQueueItem* const*>(self + 0x08);
            const GXCmdQueueItem& item = items[idx];
            if (item.flag11 != 0u) {
                continue;
            }
            const bool sample = xray_on && (((idx ^ sample_seed) & 7u) == 0u);
            const u8* p = item.stream;
            const bool need_prep =
                !fast_prep_22d1600 ||
                ((item.sort_key & 0xFFFF0000u) != static_cast<std::uint32_t>(replay_state[0]));
            if (need_prep) {
                const auto prep_fn =
                    opt ? cached_prep
                        : reinterpret_cast<PrepItemFn>((*reinterpret_cast<void** const*>(self))[0x30 / 8]);
                if (sample) {
                    const std::uint64_t t0 = __rdtsc();
                    prep_fn(self, render_ctx, replay_state, item.sort_key, 0u);
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) {
                        RecordCmd294Sample(0x01ULL << 56u, t1 - t0);
                    }
                } else {
                    prep_fn(self, render_ctx, replay_state, item.sort_key, 0u);
                }
            }

            const std::uint32_t sk = item.sort_key;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x110) = sk >> 28u;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x114) = (sk >> 22u) & 0x3Fu;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x118) = (sk >> 16u) & 0x3Fu;
            *reinterpret_cast<std::uint32_t*>(render_ctx + 0x11c) = sk & 0xFFFFu;

            for (;;) {
                const std::uint8_t op = p[0];
                if (op == 0xFFu) {
                    break;
                }
                if (op == 0xFEu) {
                    std::memcpy(&p, p + 4u + p[1], sizeof(p));
                    continue;
                }
                const std::uint16_t pkt_len = *reinterpret_cast<const std::uint16_t*>(p + 2);
                const std::size_t pad = p[1];
                const std::size_t payload_len =
                    (static_cast<std::size_t>(pkt_len) - 4u) - pad;
                const void* payload = (payload_len != 0u) ? (p + 4u + pad) : nullptr;
                if (direct_exec) {
                    if (sample) {
                        ExecCmdInlineSampled(self, render_ctx, op, payload, direct_sub_exec);
                    } else if (direct_sub_exec) {
                        ExecCmdSubInline(self, render_ctx, op, payload);
                    } else {
                        ExecCmdInline(self, render_ctx, op, payload);
                    }
                } else {
                    const auto exec_fn =
                        opt ? cached_exec
                            : reinterpret_cast<ExecCmdFn>(
                                  (*reinterpret_cast<void** const*>(self))[0x28 / 8]);
                    exec_fn(self, render_ctx, op, payload, payload_len);
                }
                p += pkt_len;
            }
        }
    }
    if (sample_call) {
        const std::uint64_t call_t1 = __rdtsc();
        if (call_t1 >= call_t0) {
            RecordCmd294Sample(0xFEULL << 56u, call_t1 - call_t0);
        }
    }
}

// ============================================================================
// [3] 0x294a400 (214 B) — ParTask_294a400 (worker chunk draw-submission wrapper)
// ============================================================================
void PS4_SYSV_ABI GameEngine_ParTask_294a400(u8* cb, const std::int32_t* range,
                                          std::uint32_t worker_id) noexcept {
    u8* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
    auto** def_ctxs = *reinterpret_cast<void***>(gx_dev + 0x58);
    void* p_def_ctx = def_ctxs[worker_id];

    void* factory = *reinterpret_cast<void**>(cb + 0x08);
    auto* factory_vtbl = *reinterpret_cast<void** const*>(factory);
    using CreateCtxFn = u8*(PS4_SYSV_ABI*)(void*, void*, void*);

    void* worker_alloc = nullptr;
    u8* worker_arena = nullptr;
    if (NativeOptActive()) {
        u8* cur_worker = *GuestTlsSlot<u8*>(0x53e4658ULL);
        worker_arena = cur_worker ? *reinterpret_cast<u8**>(cur_worker + 0xc0) : nullptr;
        if (worker_arena && *reinterpret_cast<void**>(cur_worker + 0xd0) != nullptr) {
            worker_alloc = cur_worker + 0xc8;
        }
    }

    u8* rbx = reinterpret_cast<CreateCtxFn>(factory_vtbl[0x80 / 8])(factory, p_def_ctx, worker_alloc);
    if (!rbx && worker_alloc) {
        rbx = reinterpret_cast<CreateCtxFn>(factory_vtbl[0x80 / 8])(factory, p_def_ctx, nullptr);
    }

    u8* draw_list = *reinterpret_cast<u8**>(cb + 0x10);
    void* cmd_ctx = *reinterpret_cast<void**>(rbx + 0x430);

    using VoidPtrFn = void(PS4_SYSV_ABI*)(void*);
    ResolveFn<VoidPtrFn>(0x219fb70ULL)(cmd_ctx);
    GameEngine_GXCmdQueue_ReplayRange(draw_list, rbx, static_cast<std::uint32_t>(range[0]),
                                   static_cast<std::uint32_t>(range[1]), 2u);
    ResolveFn<VoidPtrFn>(0x219fcc0ULL)(cmd_ctx);

    const std::uint32_t first_idx = static_cast<std::uint32_t>(range[0]);
    const auto* items = *reinterpret_cast<const GXCmdQueueItem* const*>(draw_list + 0x08);
    const std::uint32_t sort_key = (items[first_idx].sort_key & 0xFFFF0000u) | (first_idx & 0xFFFFu);

    using SubmitFn = std::uint8_t(PS4_SYSV_ABI*)(void*, void*, std::uint32_t);
    ResolveFn<SubmitFn>(0x2194340ULL)(*GuestPtr<void*>(0x55406c8ULL), cmd_ctx, sort_key);

    if (rbx) {
        const bool in_arena =
            (worker_arena != nullptr && rbx >= worker_arena && rbx < worker_arena + 0x60000ULL);
        using GetHeapFn = void*(PS4_SYSV_ABI*)(void*);
        void* owner_heap = in_arena ? worker_alloc : ResolveFn<GetHeapFn>(0x207b720ULL)(rbx);
        auto* rbx_vtbl = *reinterpret_cast<void** const*>(rbx);
        reinterpret_cast<VoidPtrFn>(rbx_vtbl[0])(rbx);
        auto* heap_vtbl = *reinterpret_cast<void** const*>(owner_heap);
        reinterpret_cast<FreeFn>(heap_vtbl[0x70 / 8])(owner_heap, rbx);
    }
}

// ============================================================================
// [4] 0x29487b0 (153 B) — ParTask_29487b0 (parallel pass-element worker)
// ============================================================================
void PS4_SYSV_ABI GameEngine_ParTask_29487b0(u8* cb, const std::int32_t* range) noexcept {
    alignas(16) u8 local_scope[0x80]{};
    using ScopeInitFn = void(PS4_SYSV_ABI*)(void*, void*);
    using ScopeFiniFn = void(PS4_SYSV_ABI*)(void*);
    ResolveFn<ScopeInitFn>(0x2289a70ULL)(local_scope, *reinterpret_cast<void**>(cb + 0x18));

    using ExecElemFn = void(PS4_SYSV_ABI*)(void*, std::int32_t, void*, void*);
    for (std::int32_t i = range[0]; i < range[1]; ++i) {
        void* pass_obj = *reinterpret_cast<void**>(cb + 0x08);
        void* params = *reinterpret_cast<void**>(cb + 0x10);
        auto* vtbl = *reinterpret_cast<void** const*>(pass_obj);
        reinterpret_cast<ExecElemFn>(vtbl[0x48 / 8])(pass_obj, i, local_scope, params);
    }

    ResolveFn<ScopeFiniFn>(0x2289af0ULL)(local_scope);
}

// ============================================================================
// [5] 0x0e58310 (556 B) — MatParamBuf_InitPerWorker (Site 1: [6] -> dynamic)
// ============================================================================
void PS4_SYSV_ABI GameEngine_MatParamBuf_InitPerWorker(u8* self) noexcept {
    u8* mat_res = *reinterpret_cast<u8**>(self + 0x88);
    std::int32_t ecx = -1;
    if (mat_res) {
        ecx = *reinterpret_cast<const std::int32_t*>(mat_res + 0x140) + 1;
    }
    std::int32_t eax = (ecx > 0) ? ecx : 1;
    if (*reinterpret_cast<const std::uint8_t*>(self + 0x1d) != 0u && eax <= 8) {
        eax = 9;
    }
    std::int32_t count_arg = *reinterpret_cast<const std::int32_t*>(self + 0x3c8) + 1;
    if (eax >= count_arg) {
        count_arg = eax;
    }
    if (count_arg <= 0) {
        return;
    }

    u8* scene_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
    u8* scene6070 = *reinterpret_cast<u8**>(scene_mgr + 0x6070);

    using AllocLayoutFn = void*(PS4_SYSV_ABI*)(u8*, std::uint32_t);
    void* layout =
        ResolveFn<AllocLayoutFn>(0x22f1df0ULL)(scene6070, static_cast<std::uint32_t>(count_arg) << 4u);

    const std::uint32_t num_workers = ActiveGxWorkerCount();
    constexpr std::size_t kSlotStride = 0x28u; // 40 B per worker slot

    void* alloc = *reinterpret_cast<void**>(self + 0x90);
    auto* slots = static_cast<u8*>(CallAllocAligned(alloc, static_cast<std::size_t>(num_workers) * kSlotStride, 8u));
    *reinterpret_cast<u8**>(self + 0xa0) = slots;

    if (slots) {
        using SlotCtorFn = void(PS4_SYSV_ABI*)(u8*);
        auto ctor = ResolveFn<SlotCtorFn>(0x0e4ad70ULL);
        for (std::uint32_t i = 0; i < num_workers; ++i) {
            ctor(slots + static_cast<std::size_t>(i) * kSlotStride);
        }
        *reinterpret_cast<std::uint64_t*>(self + 0x98) = static_cast<std::uint64_t>(num_workers);
    }

    using SlotInitFn = void(PS4_SYSV_ABI*)(u8*, std::int32_t, void*, void*, void*);
    auto init_slot = ResolveFn<SlotInitFn>(0x0e4aed0ULL);
    for (std::uint32_t i = 0; i < num_workers; ++i) {
        u8* cur_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
        u8* cur_6070 = *reinterpret_cast<u8**>(cur_mgr + 0x6070);
        void** arr438 = *reinterpret_cast<void***>(cur_6070 + 0x438);
        u8* cur_slots = *reinterpret_cast<u8**>(self + 0xa0);
        void* param400 = *reinterpret_cast<void**>(self + 0x400);
        init_slot(cur_slots + static_cast<std::size_t>(i) * kSlotStride, count_arg, param400,
                  layout, arr438[i]);
    }
}

// ============================================================================
// [6] 0x23824f0 (1,658 B) — DebugDrawCtx_InitPerWorker (Site 3: [6] -> dynamic)
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_DebugDrawCtx_InitPerWorker(u8* self) noexcept {
    u8* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
    u8* cg_dev = *reinterpret_cast<u8**>(gx_dev + 0x00);
    void* self_alloc = *reinterpret_cast<void**>(self + 0x68);

    using Init1Fn = std::int32_t(PS4_SYSV_ABI*)(u8*, void*, const void*, std::uint32_t, void*,
                                                std::uint32_t, std::uint64_t);
    if (ResolveFn<Init1Fn>(0x2165c10ULL)(cg_dev, self + 0x18, GuestPtr<const void>(0x473aabcULL),
                                         0u, self_alloc, 0u, 0ULL) != 0) {
        return 0u;
    }

    using InitPoolFn = std::int32_t(PS4_SYSV_ABI*)(void*, u8*, std::uint32_t, std::uint32_t, void*,
                                                   std::uint32_t, std::uint32_t, std::uint32_t);
    if (ResolveFn<InitPoolFn>(0x26d7e60ULL)(self + 0x28, cg_dev, 0x40000u, 0x10u, self_alloc, 0u,
                                            0u, 0u) != 0) {
        return 0u;
    }

    const std::uint32_t num_workers = ActiveGxWorkerCount();
    auto** worker_bufs = static_cast<void**>(
        CallAllocAligned(*reinterpret_cast<void**>(self + 0x68),
                         static_cast<std::size_t>(num_workers) * sizeof(void*), 0x10u));
    *reinterpret_cast<void***>(self + 0x30) = worker_bufs;
    *reinterpret_cast<std::int32_t*>(self + 0x38) = static_cast<std::int32_t>(num_workers);

    using InitWorkerBufFn = std::int32_t(PS4_SYSV_ABI*)(void*, void**, std::uint32_t, void*);
    auto init_buf = ResolveFn<InitWorkerBufFn>(0x26d7fb0ULL);
    for (std::uint32_t i = 0; i < num_workers; ++i) {
        if (init_buf(*reinterpret_cast<void**>(self + 0x28),
                     (*reinterpret_cast<void***>(self + 0x30)) + i, 0x10u,
                     *reinterpret_cast<void**>(self + 0x68)) != 0) {
            return 0u;
        }
    }

    auto cleanup_fail = [&]() noexcept -> std::uint8_t {
        using CleanupFn = void(PS4_SYSV_ABI*)(u8*);
        ResolveFn<CleanupFn>(0x23822c0ULL)(self);
        return 0u;
    };

    auto cg_ready = [&](void*& out_alloc, void*& out_dev20) noexcept -> bool {
        if (*reinterpret_cast<void**>(cg_dev + 0x00) == nullptr ||
            *reinterpret_cast<void**>(cg_dev + 0x08) == nullptr) {
            return false;
        }
        out_alloc = *reinterpret_cast<void**>(cg_dev + 0xdc10);
        out_dev20 = *reinterpret_cast<void**>(cg_dev + 0x20);
        return out_alloc != nullptr && out_dev20 != nullptr;
    };

    using InitStateFn = void(PS4_SYSV_ABI*)(void*, void*, const void*);

    // 1) BlendState (0x128 B) -> self+0x40
    {
        alignas(16) u8 desc[0x104]{};
        std::memcpy(desc, GuestPtr<const void>(0x473aad8ULL), 0x104u);
        desc[0x04] = 1u;
        const std::uint64_t blend_factors = 0x0000000500000004ULL;
        std::memcpy(desc + 0x08, &blend_factors, 8u);

        void* st_alloc = nullptr;
        void* dev20 = nullptr;
        if (!cg_ready(st_alloc, dev20)) {
            return cleanup_fail();
        }
        alignas(16) u8 tmp[0x128]{};
        ResolveFn<InitStateFn>(0x2178050ULL)(tmp, dev20, desc);
        void* obj = CallAllocAligned(st_alloc, 0x128u, 4u);
        if (!obj) {
            *reinterpret_cast<void**>(self + 0x40) = nullptr;
            return cleanup_fail();
        }
        std::memcpy(obj, tmp, 0x128u);
        *reinterpret_cast<void**>(self + 0x40) = obj;
    }

    // 2) DepthStencilState (0x38 B) -> self+0x48
    {
        alignas(16) u8 desc[0x34]{};
        std::memcpy(desc, GuestPtr<const void>(0x473abdcULL), 0x34u);
        desc[0x00] = 0u;
        const std::uint32_t z_zero = 0u;
        const std::uint32_t z_func = 7u;
        std::memcpy(desc + 0x04, &z_zero, 4u);
        std::memcpy(desc + 0x08, &z_func, 4u);

        void* st_alloc = nullptr;
        void* dev20 = nullptr;
        if (!cg_ready(st_alloc, dev20)) {
            return cleanup_fail();
        }
        alignas(16) u8 tmp[0x38]{};
        ResolveFn<InitStateFn>(0x21782b0ULL)(tmp, dev20, desc);
        void* obj = CallAllocAligned(st_alloc, 0x38u, 4u);
        if (!obj) {
            *reinterpret_cast<void**>(self + 0x48) = nullptr;
            return cleanup_fail();
        }
        std::memcpy(obj, tmp, 0x38u);
        *reinterpret_cast<void**>(self + 0x48) = obj;
    }

    // 3) RasterizerState A (0x24 B, scissor=0) -> self+0x50 & B (scissor=1) -> self+0x58
    {
        alignas(16) u8 desc[0x1c]{};
        std::memcpy(desc, GuestPtr<const void>(0x473ac10ULL), 0x1cu);
        const std::uint32_t zero32 = 0u;
        std::memcpy(desc + 0x00, &zero32, 4u);
        std::memcpy(desc + 0x04, &zero32, 4u);
        desc[0x08] = 0u;
        desc[0x19] = 0u;

        void* st_alloc = nullptr;
        void* dev20 = nullptr;
        if (!cg_ready(st_alloc, dev20)) {
            return cleanup_fail();
        }
        alignas(16) u8 tmp_a[0x24]{};
        ResolveFn<InitStateFn>(0x2178550ULL)(tmp_a, dev20, desc);
        void* obj_a = CallAllocAligned(st_alloc, 0x24u, 4u);
        if (!obj_a) {
            *reinterpret_cast<void**>(self + 0x50) = nullptr;
            return cleanup_fail();
        }
        std::memcpy(obj_a, tmp_a, 0x24u);
        *reinterpret_cast<void**>(self + 0x50) = obj_a;

        desc[0x19] = 1u;
        if (!cg_ready(st_alloc, dev20)) {
            return cleanup_fail();
        }
        alignas(16) u8 tmp_b[0x24]{};
        ResolveFn<InitStateFn>(0x2178550ULL)(tmp_b, dev20, desc);
        void* obj_b = CallAllocAligned(st_alloc, 0x24u, 4u);
        if (!obj_b) {
            *reinterpret_cast<void**>(self + 0x58) = nullptr;
            return cleanup_fail();
        }
        std::memcpy(obj_b, tmp_b, 0x24u);
        *reinterpret_cast<void**>(self + 0x58) = obj_b;
    }

    // 4) SamplerState (0x40 B) -> self+0x60
    {
        alignas(16) u8 desc[0x38]{};
        std::memcpy(desc, GuestPtr<const void>(0x473ac2cULL), 0x38u);
        const std::uint32_t filter6 = 6u;
        const std::uint32_t zero32 = 0u;
        std::memcpy(desc + 0x00, &filter6, 4u);
        std::memcpy(desc + 0x2c, &zero32, 4u);
        std::memcpy(desc + 0x30, &zero32, 4u);

        void* st_alloc = nullptr;
        void* dev20 = nullptr;
        if (!cg_ready(st_alloc, dev20)) {
            return cleanup_fail();
        }
        alignas(16) u8 tmp[0x40]{};
        ResolveFn<InitStateFn>(0x2178750ULL)(tmp, dev20, desc);
        void* obj = CallAllocAligned(st_alloc, 0x40u, 0x10u);
        if (!obj) {
            *reinterpret_cast<void**>(self + 0x60) = nullptr;
            return cleanup_fail();
        }
        std::memcpy(obj, tmp, 0x40u);
        *reinterpret_cast<void**>(self + 0x60) = obj;
    }

    // 5) Root debug draw object (0xb0 B) -> self+0x00
    void* sys_alloc = *GuestPtr<void*>(0x5540680ULL);
    auto* root = static_cast<u8*>(CallAllocAligned(sys_alloc, 0xb0u, 0x10u));
    if (root) {
        *reinterpret_cast<std::uint64_t*>(root + 0x50) = 0ULL;
        *reinterpret_cast<std::uint64_t*>(root + 0x48) = 0ULL;
        *reinterpret_cast<std::uint32_t*>(root + 0x10) = 0u;
        *reinterpret_cast<std::uint64_t*>(root + 0x08) = 0ULL;
        *reinterpret_cast<std::uint64_t*>(root + 0x00) = 0ULL;
        *reinterpret_cast<std::uint32_t*>(root + 0x14) = 0x3f800000u; // 1.0f
        root[0x18] = 0u;
        root[0x34] = 0u;
        std::memset(root + 0x1c, 0, 24u);
        *reinterpret_cast<std::uint32_t*>(root + 0x38) = 0x3f800000u; // 1.0f
        *reinterpret_cast<std::uint32_t*>(root + 0x3c) = 0x3f800000u; // 1.0f
        *reinterpret_cast<std::uint32_t*>(root + 0x40) = 0xffffffffu;
        root[0xa0] = 0u;
        *reinterpret_cast<u8**>(root + 0xa8) = self;
    }
    *reinterpret_cast<u8**>(self + 0x00) = root;
    u8* cur_gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
    *reinterpret_cast<void**>(root + 0x00) = *reinterpret_cast<void**>(cur_gx_dev + 0x10);
    return 1u;
}

// ============================================================================
// [7] 0x0ec7f50 (20 B) — GXCmdQueue_Op1_SetLayerStage
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXCmdQueue_Op1_SetLayerStage(u8* render_ctx,
                                                       const std::uint16_t* payload) noexcept {
    *reinterpret_cast<std::uint32_t*>(render_ctx + 0x110) = static_cast<std::uint32_t>(payload[0]);
    *reinterpret_cast<std::uint32_t*>(render_ctx + 0x114) = static_cast<std::uint32_t>(payload[1]);
}

// ============================================================================
// [8] 0x0ec7f70 (58 B) — GXCmdQueue_Op2_SetCameraCtx
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXCmdQueue_Op2_SetCameraCtx(u8* render_ctx, const void* payload) noexcept {
    void* cam_dst = render_ctx + 0x660;
    using UnpackCamFn = void(PS4_SYSV_ABI*)(const void*, void*);
    using SetCamFn = void(PS4_SYSV_ABI*)(void*, void*);
    ResolveFn<UnpackCamFn>(0x0ec6e80ULL)(payload, cam_dst);
    ResolveFn<SetCamFn>(0x2192d20ULL)(render_ctx + 0x440, cam_dst);
    ResolveFn<SetCamFn>(0x2290dd0ULL)(render_ctx, cam_dst);
}

// ============================================================================
// [9] 0x0ec7c90 (196 B) — GXCmdQueue_ExecCmd (vtable+0x28 bytecode dispatcher)
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_GXCmdQueue_ExecCmd(u8* self, u8* render_ctx, std::uint32_t op,
                                                     const void* payload,
                                                     std::size_t /*payload_len*/) noexcept {
    return ExecCmdInline(self, render_ctx, op, payload);
}

// ============================================================================
// [10] 0x228c920 (498 B) — GXDrawBucketMap_EnsureKey (case 0xF8 lock-free opt)
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXDrawBucketMap_EnsureKey(u8* mgr, std::uint32_t sort_key,
                                                    u8* render_ctx) noexcept {
    const std::uint32_t bucket = sort_key & 0xFFFF0000u;
    const std::uint32_t hi16 = sort_key >> 16u;

    // Mode 2 lock-free fast path: ~97% of concurrent worker calls hit an already-registered
    // 16-bit bucket key; avoid locking the global DLMutex (`mgr + 0x158`) completely.
    if (NativeOptActive()) {
        if (g_f8_active_mgr.load(std::memory_order_acquire) == mgr) {
            auto* head = *reinterpret_cast<RbBucketNode* const*>(mgr + 0x138);
            const std::uint64_t sz = *reinterpret_cast<const std::uint64_t*>(mgr + 0x140);
            if (head != nullptr && sz != 0ULL &&
                g_f8_active_head.load(std::memory_order_relaxed) == head) {
                const std::uint64_t word =
                    g_f8_bitmap[hi16 >> 6u].load(std::memory_order_acquire);
                if ((word & (1ULL << (hi16 & 63u))) != 0ULL) {
                    return;
                }
            }
        }
    }

    u8* mtx = mgr + 0x158;
    auto* mtx_vtbl = *reinterpret_cast<void** const*>(mtx);
    using LockFn = void(PS4_SYSV_ABI*)(void*, std::int32_t);
    using UnlockFn = void(PS4_SYSV_ABI*)(void*);
    reinterpret_cast<LockFn>(mtx_vtbl[0x18 / 8])(mtx, -1);

    auto* head = *reinterpret_cast<RbBucketNode**>(mgr + 0x138);
    RbBucketNode* cur = head->parent;
    RbBucketNode* best = head;
    while (!cur->is_nil) {
        if (cur->key < bucket) {
            cur = cur->right;
        } else {
            best = cur;
            cur = cur->left;
        }
    }

    if (best != head && bucket >= best->key) {
        if (NativeOptActive()) {
            MarkF8FastBitmapLocked(mgr, head, hi16);
        }
        mtx_vtbl = *reinterpret_cast<void** const*>(mtx);
        reinterpret_cast<UnlockFn>(mtx_vtbl[0x28 / 8])(mtx);
        return;
    }

    auto* ctx_vtbl = *reinterpret_cast<void** const*>(render_ctx);
    using AllocBucketObjFn = void*(PS4_SYSV_ABI*)(u8*, void*, void*);
    void* obj = reinterpret_cast<AllocBucketObjFn>(ctx_vtbl[0x80 / 8])(
        render_ctx, *reinterpret_cast<void**>(render_ctx + 0x430), *GuestPtr<void*>(0x5540688ULL));
    if (obj != nullptr) {
        BucketPair pair{bucket, 0u, obj};
        u8* map_ptr = mgr + 0x130;
        head = *reinterpret_cast<RbBucketNode**>(mgr + 0x138);
        RbBucketNode* parent = head;
        RbBucketNode* probe = head->parent;
        bool add_left = true;
        while (!probe->is_nil) {
            parent = probe;
            add_left = (bucket < probe->key);
            probe = add_left ? probe->left : probe->right;
        }

        using InsertAtFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, RbBucketNode*,
                                               const BucketPair*);
        auto insert_at = ResolveFn<InsertAtFn>(0x228d690ULL);
        alignas(8) u8 out_iter[0x20]{};

        bool do_insert = false;
        if (add_left) {
            if (parent == head->left) {
                insert_at(out_iter, map_ptr, 1u, parent, &pair);
                do_insert = true;
            } else {
                // Decrement iterator `parent` to find predecessor in RB-tree
                RbBucketNode* pred = parent;
                if (pred->is_nil) {
                    pred = pred->right;
                } else if (!pred->left->is_nil) {
                    pred = pred->left;
                    while (!pred->right->is_nil) {
                        pred = pred->right;
                    }
                } else {
                    RbBucketNode* up = pred->parent;
                    while (!up->is_nil && pred == up->left) {
                        pred = up;
                        up = up->parent;
                    }
                    if (!pred->is_nil) {
                        pred = up;
                    }
                }
                if (pred->key < bucket) {
                    insert_at(out_iter, map_ptr, 1u, parent, &pair);
                    do_insert = true;
                }
            }
        } else {
            if (parent->key < bucket) {
                insert_at(out_iter, map_ptr, 0u, parent, &pair);
                do_insert = true;
            }
        }
        (void)do_insert;

        auto& max_bucket = *reinterpret_cast<std::uint32_t*>(mgr + 0x150);
        if (BbDynShadow::ShouldUpdateRenderJobHighestSortKey(bucket) && max_bucket < bucket) {
            max_bucket = bucket;
        }
        if (NativeOptActive()) {
            MarkF8FastBitmapLocked(mgr, head, hi16);
        }
    }

    mtx_vtbl = *reinterpret_cast<void** const*>(mtx);
    reinterpret_cast<UnlockFn>(mtx_vtbl[0x28 / 8])(mtx);
}

// ============================================================================
// [11] 0x228cf20 (176 B) — GXSceneQueue_FlushDeferredFree
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXSceneQueue_FlushDeferredFree(u8* mgr) noexcept {
    auto* cur = *reinterpret_cast<u8***>(mgr + 0x1b8);
    auto* end = *reinterpret_cast<u8***>(mgr + 0x1c0);
    if (cur != end) {
        using DtorFn = void(PS4_SYSV_ABI*)(void*);
        for (; cur != end; ++cur) {
            u8* obj = *cur;
            if (obj) {
                void* sys_alloc = *GuestPtr<void*>(0x5540680ULL);
                auto* obj_vtbl = *reinterpret_cast<void** const*>(obj);
                reinterpret_cast<DtorFn>(obj_vtbl[0])(obj);
                auto* alloc_vtbl = *reinterpret_cast<void** const*>(sys_alloc);
                reinterpret_cast<FreeFn>(alloc_vtbl[0x70 / 8])(sys_alloc, obj);
                end = *reinterpret_cast<u8***>(mgr + 0x1c0);
            }
        }
        *reinterpret_cast<u8***>(mgr + 0x1c0) = *reinterpret_cast<u8***>(mgr + 0x1b8);
    }

    if (*reinterpret_cast<void**>(mgr + 0x178) != *reinterpret_cast<void**>(mgr + 0x180)) {
        u8* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
        using FlushFn = void(PS4_SYSV_ABI*)(void*);
        ResolveFn<FlushFn>(0x21b8710ULL)(gx_dev + 0x278);
    }
}

// ============================================================================
// [12] 0x228c310 (286 B) — GXDrawBucketMap_ClearFrame (resets L1 bitmap)
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_GXDrawBucketMap_ClearFrame(u8* mgr) noexcept {
    using ClearSubFn = void(PS4_SYSV_ABI*)(u8*);
    ResolveFn<ClearSubFn>(0x0e45260ULL)(mgr + 0x08);

    auto* head = *reinterpret_cast<RbBucketNode**>(mgr + 0x138);
    RbBucketNode* node = head->left;
    using DtorFn = void(PS4_SYSV_ABI*)(void*);
    while (node != *reinterpret_cast<RbBucketNode* const*>(mgr + 0x138)) {
        u8* val = node->value;
        if (val) {
            void* alloc = *GuestPtr<void*>(0x5540688ULL);
            auto* val_vtbl = *reinterpret_cast<void** const*>(val);
            reinterpret_cast<DtorFn>(val_vtbl[0])(val);
            auto* alloc_vtbl = *reinterpret_cast<void** const*>(alloc);
            reinterpret_cast<FreeFn>(alloc_vtbl[0x70 / 8])(alloc, val);
        }
        if (!node->is_nil) {
            RbBucketNode* right = node->right;
            if (!right->is_nil) {
                node = right;
                while (!node->left->is_nil) {
                    node = node->left;
                }
            } else {
                RbBucketNode* prev = node;
                node = prev->parent;
                while (!node->is_nil && prev == node->right) {
                    prev = node;
                    node = node->parent;
                }
            }
        }
    }

    using EraseTreeFn = void(PS4_SYSV_ABI*)(void*, RbBucketNode*);
    ResolveFn<EraseTreeFn>(0x228d060ULL)(mgr + 0x130, node->parent);

    head = *reinterpret_cast<RbBucketNode**>(mgr + 0x138);
    head->parent = head;
    head->left = head;
    head->right = head;
    *reinterpret_cast<std::uint64_t*>(mgr + 0x140) = 0ULL;
    *reinterpret_cast<std::uint32_t*>(mgr + 0x150) = 0u;
    *reinterpret_cast<std::uint64_t*>(mgr + 0xb8) = 0ULL;
    *reinterpret_cast<std::uint32_t*>(mgr + 0xc0) = 0u;
    *reinterpret_cast<std::uint8_t*>(mgr + 0xc4) = 1u;

    if (NativeOptActive() || g_f8_active_mgr.load(std::memory_order_relaxed) == mgr) {
        ClearF8FastBitmapLocked(mgr, head);
    }
    return 1u;
}

// ============================================================================
// [13] 0x225d020 (210 B) — InstancedDraw_Emit (op 4 callback for instanced draws)
// Eliminates the per-draw TLSF scratch array alloc+zero+free around sub_225d410.
// ============================================================================
void PS4_SYSV_ABI GameEngine_InstancedDraw_Emit(u8* render_ctx, u8* pkt) noexcept {
    GameEngine_InstancedDraw_SortAndEmit(render_ctx, pkt, nullptr);
}

// ============================================================================
// [14] 0x225d410 (3,569 B) — InstancedDraw_SortAndEmit
// Eliminates per-draw heap std::map<uint16_t, std::vector<uint32_t>> RB-tree
// construction/teardown and virtual GetHeapProperties checks on EVERY instanced
// draw replay inside 0x294a400 (even when count == 1 or mat[+0xd0] != 0).
// ============================================================================
void PS4_SYSV_ABI GameEngine_InstancedDraw_SortAndEmit(u8* render_ctx, u8* pkt,
                                                       void** /*scratch_out*/) noexcept {
    const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(pkt + 0x60);
    if (count == 0u) {
        return;
    }

    auto** const items = reinterpret_cast<void**>(pkt + 0x68);
    auto* const first_item = static_cast<u8*>(items[0]);
    auto* const first_mat =
        *reinterpret_cast<u8* const*>(*reinterpret_cast<u8* const*>(first_item + 0x10) + 0x30);

    InstDrawParamBlock param = GetInstDrawParamTemplate();
    const std::int32_t fld00 = static_cast<std::int32_t>(*reinterpret_cast<const std::int8_t*>(pkt + 0x1a));
    const std::uint32_t fld04 = static_cast<std::uint32_t>(pkt[0x1b]);
    void* const pkt_p00 = *reinterpret_cast<void* const*>(pkt + 0x00);
    void* const pkt_p08 = *reinterpret_cast<void* const*>(pkt + 0x08);
    void* const pkt_p10 = *reinterpret_cast<void* const*>(pkt + 0x10);
    void* const pkt_p20 = *reinterpret_cast<void* const*>(pkt + 0x20);
    const std::uint8_t is_skinned = pkt[0x1c];

    std::memcpy(param.bytes + 0x000, &fld00, sizeof(fld00));
    std::memcpy(param.bytes + 0x004, &fld04, sizeof(fld04));
    std::memcpy(param.bytes + 0x170, &pkt_p08, sizeof(pkt_p08));
    std::memcpy(param.bytes + 0x178, &pkt_p00, sizeof(pkt_p00));
    std::memcpy(param.bytes + 0x180, &first_mat, sizeof(first_mat));
    std::memcpy(param.bytes + 0x198, &pkt_p10, sizeof(pkt_p10));
    param.bytes[0x1a8] = is_skinned;

    using EmitDrawFn = void(PS4_SYSV_ABI*)(u8*, void*, void*, void**, std::uint32_t, void*);
    const auto emit_fn = ResolveFn<EmitDrawFn>(0x2254a10ULL);

    if (count == 1u) {
        emit_fn(render_ctx, pkt_p00, pkt_p20, items, 1u, param.bytes);
        return;
    }

    std::uint32_t raw_limit = 1024u;
    if (is_skinned != 0u) {
        const auto* mesh_info = *reinterpret_cast<const u8* const*>(first_item + 0x08);
        const std::uint32_t bone_cnt = *reinterpret_cast<const std::uint32_t*>(mesh_info + 0xa0);
        raw_limit = (bone_cnt != 0u) ? (1024u / bone_cnt) : 128u;
    }
    const std::uint32_t chunk_max =
        (raw_limit == 0u) ? 1u : ((raw_limit <= 128u) ? raw_limit : 128u);

    auto emit_chunks = [&](void** ptr, std::uint32_t n) noexcept {
        for (std::uint32_t off = 0u; off < n; off += chunk_max) {
            const std::uint32_t take = ((n - off) < chunk_max) ? (n - off) : chunk_max;
            emit_fn(render_ctx, pkt_p00, pkt_p20, ptr + off, take, param.bytes);
        }
    };

    if (first_mat[0xd0] != 0u) {
        emit_chunks(items, count);
        return;
    }

    const std::uint16_t k0 = *reinterpret_cast<const std::uint16_t*>(first_mat + 0xd2);
    bool all_same = true;
    for (std::uint32_t i = 1u; i < count; ++i) {
        const auto* it = static_cast<const u8*>(items[i]);
        const auto* mat =
            *reinterpret_cast<const u8* const*>(*reinterpret_cast<const u8* const*>(it + 0x10) + 0x30);
        if (*reinterpret_cast<const std::uint16_t*>(mat + 0xd2) != k0) {
            all_same = false;
            break;
        }
    }
    if (all_same) {
        emit_chunks(items, count);
        return;
    }

    struct KeyIdx {
        std::uint16_t key;
        std::uint16_t pad;
        std::uint32_t idx;
    };
    constexpr std::uint32_t kStackCap = 256u;
    KeyIdx stack_keys[kStackCap];
    void* stack_ptrs[kStackCap];
    std::vector<KeyIdx> heap_keys;
    std::vector<void*> heap_ptrs;
    KeyIdx* keys = stack_keys;
    void** sorted_ptrs = stack_ptrs;
    if (count > kStackCap) {
        heap_keys.resize(count);
        heap_ptrs.resize(count);
        keys = heap_keys.data();
        sorted_ptrs = heap_ptrs.data();
    }

    for (std::uint32_t i = 0u; i < count; ++i) {
        const auto* it = static_cast<const u8*>(items[i]);
        const auto* mat =
            *reinterpret_cast<const u8* const*>(*reinterpret_cast<const u8* const*>(it + 0x10) + 0x30);
        keys[i] = {*reinterpret_cast<const std::uint16_t*>(mat + 0xd2), 0u, i};
    }

    // Stable sort by uint16_t key ascending (mirrors std::map<int, std::vector<int>>).
    if (count <= 32u) {
        for (std::uint32_t i = 1u; i < count; ++i) {
            const KeyIdx cur = keys[i];
            std::uint32_t j = i;
            while (j > 0u && keys[j - 1u].key > cur.key) {
                keys[j] = keys[j - 1u];
                --j;
            }
            keys[j] = cur;
        }
    } else {
        std::stable_sort(keys, keys + count,
                         [](const KeyIdx& a, const KeyIdx& b) noexcept { return a.key < b.key; });
    }

    for (std::uint32_t i = 0u; i < count; ++i) {
        sorted_ptrs[i] = items[keys[i].idx];
    }

    std::uint32_t run_start = 0u;
    while (run_start < count) {
        const std::uint16_t run_key = keys[run_start].key;
        std::uint32_t run_end = run_start + 1u;
        while (run_end < count && keys[run_end].key == run_key) {
            ++run_end;
        }
        emit_chunks(sorted_ptrs + run_start, run_end - run_start);
        run_start = run_end;
    }
}

// ============================================================================
// [15] 0x22d1990 (116 B) — GXCmdQueueSub_ExecCmd (retail subclass vtbl[+0x28])
// Handles op 8 (noop), op 7 (frustum+cam), op 6 (sub_22d46b0), else delegates
// to base ExecCmdInline (0x0ec7c90). Inlined directly inside 0x0ec7470.
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_GXCmdQueueSub_ExecCmd(u8* self, u8* render_ctx,
                                                           std::uint32_t op, const void* payload,
                                                           std::size_t /*payload_len*/) noexcept {
    return ExecCmdSubInline(self, render_ctx, op, payload);
}

// ============================================================================
// [16..19] 0x22e7140 / 0x22d9ea0 / 0x221eaa0 / 0x2236c40 (2,960 B total)
// Inline Park-Miller hash nested bank lookups (0 PLT libc ldiv calls).
// ============================================================================
void* PS4_SYSV_ABI GameEngine_LightBank_Lookup(u8* host, const std::uint32_t* key_pair) noexcept {
    return NestedBankLookupImpl<0x318u, 0x670u>(host, key_pair);
}

void* PS4_SYSV_ABI GameEngine_FogBank_Lookup(u8* host, const std::uint32_t* key_pair) noexcept {
    return NestedBankLookupImpl<0x010u, 0x180u>(host, key_pair);
}

void* PS4_SYSV_ABI GameEngine_EnvBankA_Lookup(u8* host, const std::uint32_t* key_pair) noexcept {
    return NestedBankLookupImpl<0x010u, 0x1c8u>(host, key_pair);
}

void* PS4_SYSV_ABI GameEngine_EnvBankB_Lookup(u8* host, const std::uint32_t* key_pair) noexcept {
    return NestedBankLookupImpl<0x010u, 0x128u>(host, key_pair);
}

// ============================================================================
// [20] 0x2254a10 (2,504 B) — InstancedDraw_RecordPass
// Zero-alloc stack staging for <= 39 static/low-bone instanced batches +
// 1/8-sampled sub-phase X-Ray inside Cmd294XRay.
// ============================================================================
void PS4_SYSV_ABI GameEngine_InstancedDraw_RecordPass(u8* render_ctx, u8* model_res, void* arg_rdx,
                                                      void** items, std::uint32_t count,
                                                      u8* param) noexcept {
    if (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Audit) [[unlikely]] {
        const std::uint32_t pass_id = *reinterpret_cast<const std::uint32_t*>(render_ctx + 0x114);
        const std::int32_t pass_type = *reinterpret_cast<const std::int32_t*>(param + 0x00);
        if (pass_id == 0x3eu || pass_type == 4 || pass_type == 5) {
            std::uint64_t dlo = ~0ULL;
            std::uint64_t dhi = ~0ULL;
            std::uint64_t hook_vtbl_rva = 0ULL;
            if (count > 0u && items != nullptr && items[0] != nullptr) {
                const auto* item0 = static_cast<const u8*>(items[0]);
                dlo = *reinterpret_cast<const std::uint64_t*>(item0 + 0x20);
                dhi = *reinterpret_cast<const std::uint64_t*>(item0 + 0x28);
                if (void* const ch = *reinterpret_cast<void* const*>(item0 + 0x18)) {
                    const std::uint64_t v = *reinterpret_cast<const std::uint64_t*>(ch);
                    hook_vtbl_rva = (v >= g_ge_image_base) ? (v - g_ge_image_base) : v;
                }
            }
            Vulkan::AuditObservePlaybackDrawGlobal(
                static_cast<Vulkan::GpuSkinAuditDrawSrc>(2u), model_res, hook_vtbl_rva, pass_type,
                count, dlo, dhi);
        }
    }
    auto* const gx_state = *GuestPtr<u8*>(0x5540dd8ULL);
    const bool batch_enabled = (gx_state[0x78bf] != 0u) && (param[0x1a8] != 0u);
    const bool opt = NativeOptActive();
    const bool sample =
        opt && Cmd294XRayEnabled() &&
        (((reinterpret_cast<std::uintptr_t>(items) >> 4u) ^
          g_cmd294_seed.load(std::memory_order_relaxed)) &
         7u) == 0u;

    alignas(16) u8 draw_obj[0x400];
    using InitDrawObjFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*);
    using SetupEnvFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
    using FillInstFn = void(PS4_SYSV_ABI*)(std::uint32_t, void*, void*, void*, void*, void*,
                                           std::uint32_t, void*, void*);
    using UpdateSubFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                            const void*, std::uint32_t, std::uint32_t);
    using BindBoneCbFn = void(PS4_SYSV_ABI*)(void*, void*);
    using FinalizeEnvFn = void(PS4_SYSV_ABI*)(void*);
    using DispatchMeshFn = std::uint32_t(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, void**,
                                                        std::uint8_t);

    std::uint64_t t0 = sample ? __rdtsc() : 0ULL;
    ResolveFn<InitDrawObjFn>(0x224c940ULL)(draw_obj, render_ctx + 0x720, render_ctx + 0x440, arg_rdx);
    if (sample) {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x224c940ULL, t1 - t0);
    }

    *reinterpret_cast<std::uint64_t*>(draw_obj + 0x1a0) = 0ULL;
    *reinterpret_cast<std::uint32_t*>(draw_obj + 0x018) =
        *reinterpret_cast<const std::uint32_t*>(param + 0x170);

    if (sample) t0 = __rdtsc();
    ResolveFn<SetupEnvFn>(0x2251f10ULL)(render_ctx, draw_obj, param);
    if (sample) {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x2251f10ULL, t1 - t0);
    }

    if (count >= 2u && !batch_enabled) {
        *reinterpret_cast<std::uint64_t*>(draw_obj + 0x030) = 0xFFFFFFFFFFFFFFFFULL;
        *reinterpret_cast<std::uint64_t*>(draw_obj + 0x038) = 0xFFFFFFFFFFFFFFFFULL;
    }

    constexpr std::size_t kStackInstCap = 8192u;
    constexpr std::size_t kStackBoneCap = 8192u;
    alignas(16) u8 stack_inst_buf[kStackInstCap];
    alignas(16) u8 stack_bone_buf[kStackBoneCap];

    std::uint32_t bones_per_inst = 0u;
    u8* inst_buf = nullptr;
    u8* bone_buf = nullptr;
    bool heap_allocated = false;
    void* worker_alloc = nullptr;

    if (count > 1u && batch_enabled) {
        const auto* first_item = static_cast<const u8*>(items[0]);
        const auto* mesh_info = *reinterpret_cast<const u8* const*>(first_item + 0x08);
        bones_per_inst = *reinterpret_cast<const std::uint32_t*>(mesh_info + 0xa0);
        if (bones_per_inst * count <= 1024u) {
            const std::size_t inst_bytes = static_cast<std::size_t>(count) * 0xd0u;
            const std::size_t bone_bytes =
                static_cast<std::size_t>(bones_per_inst) * static_cast<std::size_t>(count) * 48u;
            if (opt && inst_bytes <= kStackInstCap && bone_bytes <= kStackBoneCap) {
                inst_buf = stack_inst_buf;
                bone_buf = (bone_bytes > 0u) ? stack_bone_buf : nullptr;
            } else {
                u8* cur_worker = *GuestTlsSlot<u8*>(0x53e4658ULL);
                worker_alloc = cur_worker + 0xc8;
                inst_buf = static_cast<u8*>(CallAllocAligned(worker_alloc, inst_bytes, 16u));
                bone_buf = static_cast<u8*>(CallAllocAligned(worker_alloc, bone_bytes, 16u));
                heap_allocated = true;
            }
        }
    }

    const auto fill_inst_fn = ResolveFn<FillInstFn>(0x2253970ULL);
    const auto update_sub_fn = ResolveFn<UpdateSubFn>(0x2168a20ULL);

    if (count > 0u) {
        std::uint64_t fill_cyc = 0ULL;
        std::uint64_t upd_cyc = 0ULL;
        if (inst_buf != nullptr) {
            const bool elide_dead_inst_cbs =
                opt && (*GuestPtr<const std::uint8_t>(0x5540dd5ULL) == 0u);
            alignas(16) __m128 batch_inv_t[4];
            bool batch_inv_t_ready = false;
            std::uint32_t bone_off = 0u;
            u8* dst_inst = inst_buf;
            for (std::uint32_t i = 0u; i < count; ++i) {
                u8* dst_bone =
                    (bone_buf != nullptr) ? (bone_buf + static_cast<std::size_t>(bone_off) * 48u)
                                          : nullptr;
                auto* item = static_cast<u8*>(items[i]);
                u8* p10 = *reinterpret_cast<u8**>(item + 0x10);
                if (sample) t0 = __rdtsc();
                if (elide_dead_inst_cbs && i > 0u) {
                    FillInstancedRowFast(i, p10, render_ctx, draw_obj, item, param, dst_inst,
                                         dst_bone, batch_inv_t, batch_inv_t_ready);
                } else {
                    const std::int64_t rem = reinterpret_cast<std::int64_t>(p10) % 100000LL;
                    const std::uint32_t seed = static_cast<std::uint32_t>(rem >= 0 ? rem : -rem);
                    fill_inst_fn(i, p10, render_ctx, draw_obj, item, param, seed, dst_inst, dst_bone);
                }
                if (sample) {
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) fill_cyc += (t1 - t0);
                }
                bone_off += bones_per_inst;
                dst_inst += 0xd0u;
            }
        } else {
            auto* const cb_table = *reinterpret_cast<u8* const*>(gx_state + 0x6070);
            alignas(16) u8 single_inst_buf[0xd0];
            std::uint32_t bone_off = 0u;
            for (std::uint32_t i = 0u; i < count; ++i) {
                u8* dst_bone =
                    (bone_buf != nullptr) ? (bone_buf + static_cast<std::size_t>(bone_off) * 48u)
                                          : nullptr;
                auto* item = static_cast<u8*>(items[i]);
                void* p10 = *reinterpret_cast<void**>(item + 0x10);
                const std::int64_t rem = reinterpret_cast<std::int64_t>(p10) % 100000LL;
                const std::uint32_t seed = static_cast<std::uint32_t>(rem >= 0 ? rem : -rem);
                if (sample) t0 = __rdtsc();
                fill_inst_fn(i, p10, render_ctx, draw_obj, item, param, seed, single_inst_buf, dst_bone);
                if (sample) {
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) fill_cyc += (t1 - t0);
                }
                u8* gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
                u8* gnm = *reinterpret_cast<u8**>(gctx + 0x08);
                void* cb_res = *reinterpret_cast<void**>(cb_table + static_cast<std::size_t>(i) * 8u + 0xed0u);
                if (sample) t0 = __rdtsc();
                update_sub_fn(gnm, gnm + 0xb730, cb_res, 0u, 0u, single_inst_buf, 0u, 0u);
                if (sample) {
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) upd_cyc += (t1 - t0);
                }
                bone_off += bones_per_inst;
            }
        }
        if (sample && fill_cyc > 0ULL) {
            RecordCmd294Sample((0x05ULL << 56u) | 0x2253970ULL, fill_cyc);
        }
        if (sample && upd_cyc > 0ULL) {
            RecordCmd294Sample((0x05ULL << 56u) | 0x2168a20ULL, upd_cyc);
        }
    }

    if (inst_buf != nullptr) {
        auto* const cb_table = *reinterpret_cast<u8* const*>(gx_state + 0x6070);
        const std::size_t islot =
            (count < 3u) ? 0u : ((count < 5u) ? 1u : ((count < 17u) ? 2u : ((count <= 64u) ? 3u : 4u)));
        u8* const inst_cb = *reinterpret_cast<u8**>(cb_table + islot * 8u + 0x360u);

        u8* gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
        *reinterpret_cast<u8**>(gctx + 0x6a0) = inst_cb;
        if (*reinterpret_cast<std::uint32_t*>(gctx + 0x6f0) > 4u) {
            *reinterpret_cast<std::uint32_t*>(gctx + 0x6f0) = 4u;
        }
        if (*reinterpret_cast<std::uint32_t*>(gctx + 0x6f4) < 5u) {
            *reinterpret_cast<std::uint32_t*>(gctx + 0x6f4) = 5u;
        }
        u8* gnm = *reinterpret_cast<u8**>(gctx + 0x08);
        *reinterpret_cast<std::uint64_t*>(gnm + 0x78) |= 0x100000ULL;
        MarkGnmResourceUsage(inst_cb, 0x10010ULL);
        *reinterpret_cast<u8**>(gnm + 0xc168) = inst_cb;

        gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
        *reinterpret_cast<u8**>(gctx + 0x988) = inst_cb;
        if (*reinterpret_cast<std::uint32_t*>(gctx + 0x9d8) > 4u) {
            *reinterpret_cast<std::uint32_t*>(gctx + 0x9d8) = 4u;
        }
        if (*reinterpret_cast<std::uint32_t*>(gctx + 0x9dc) < 5u) {
            *reinterpret_cast<std::uint32_t*>(gctx + 0x9dc) = 5u;
        }
        gnm = *reinterpret_cast<u8**>(gctx + 0x08);
        *reinterpret_cast<std::uint64_t*>(gnm + 0x1978) |= 0x100000ULL;
        MarkGnmResourceUsage(inst_cb, 0x100010ULL);
        *reinterpret_cast<u8**>(gnm + 0xd548) = inst_cb;

        gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
        gnm = *reinterpret_cast<u8**>(gctx + 0x08);
        if (sample) t0 = __rdtsc();
        update_sub_fn(gnm, gnm + 0xb730, inst_cb, 0u, 0u, inst_buf, 0u, 0u);
        if (sample) {
            const std::uint64_t t1 = __rdtsc();
            if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x2168a20ULL, t1 - t0);
        }
        *reinterpret_cast<u8**>(draw_obj + 0x1d0) = inst_cb;

        if (bone_buf != nullptr) {
            if (*GuestPtr<const std::uint8_t>(0x513ae7eULL) != 0u) {
                const std::uint32_t tot_bones = bones_per_inst * count;
                u8* bone_cb = nullptr;
                if (tot_bones <= 1024u) {
                    const std::size_t bslot =
                        (tot_bones < 3u)     ? 0u
                        : (tot_bones < 5u)   ? 1u
                        : (tot_bones < 17u)  ? 2u
                        : (tot_bones < 65u)  ? 3u
                        : (tot_bones < 129u) ? 4u
                        : (tot_bones < 257u) ? 5u
                        : (tot_bones < 513u) ? 6u
                                             : 7u;
                    bone_cb = *reinterpret_cast<u8**>(cb_table + bslot * 8u + 0x388u);
                }
                *reinterpret_cast<u8**>(draw_obj + 0x1c8) = bone_cb;
                ResolveFn<BindBoneCbFn>(0x224d880ULL)(draw_obj, bone_cb);
                gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
                *reinterpret_cast<u8**>(gctx + 0x6a8) = bone_cb;
                if (*reinterpret_cast<std::uint32_t*>(gctx + 0x6f0) > 5u) {
                    *reinterpret_cast<std::uint32_t*>(gctx + 0x6f0) = 5u;
                }
                if (*reinterpret_cast<std::uint32_t*>(gctx + 0x6f4) < 6u) {
                    *reinterpret_cast<std::uint32_t*>(gctx + 0x6f4) = 6u;
                }
                gnm = *reinterpret_cast<u8**>(gctx + 0x08);
                *reinterpret_cast<std::uint64_t*>(gnm + 0x78) |= 0x200000ULL;
                MarkGnmResourceUsage(bone_cb, 0x10020ULL);
                *reinterpret_cast<u8**>(gnm + 0xc170) = bone_cb;
                gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
                gnm = *reinterpret_cast<u8**>(gctx + 0x08);
                update_sub_fn(gnm, gnm + 0xb730, bone_cb, 0u, 0u, bone_buf, 0u, 0u);
            } else if (*GuestPtr<const std::uint8_t>(0x513ae7dULL) != 0u) {
                const std::size_t sslot =
                    (count < 3u) ? 0u : ((count < 5u) ? 1u : ((count <= 16u) ? 2u : ((count <= 64u) ? 3u : 4u)));
                u8* const bone_res = *reinterpret_cast<u8**>(cb_table + sslot * 8u + 0x3c8u);
                u8* const bone_srv = *reinterpret_cast<u8**>(cb_table + sslot * 8u + 0x3f0u);
                gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
                *reinterpret_cast<u8**>(gctx + 0x4b8) = bone_srv;
                if (*reinterpret_cast<std::uint32_t*>(gctx + 0x678) > 3u) {
                    *reinterpret_cast<std::uint32_t*>(gctx + 0x678) = 3u;
                }
                if (*reinterpret_cast<std::uint32_t*>(gctx + 0x67c) < 4u) {
                    *reinterpret_cast<std::uint32_t*>(gctx + 0x67c) = 4u;
                }
                gnm = *reinterpret_cast<u8**>(gctx + 0x08);
                *reinterpret_cast<std::uint64_t*>(gnm + 0x68) |= 0x8ULL;
                *reinterpret_cast<u8**>(gnm + 0xbd60) = bone_srv;
                gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
                gnm = *reinterpret_cast<u8**>(gctx + 0x08);
                update_sub_fn(gnm, gnm + 0xb730, bone_res, 0u, 0u, bone_buf, 0u, 0u);
            }
        }

        if (heap_allocated && worker_alloc != nullptr) {
            auto* alloc_vtbl = *reinterpret_cast<void** const*>(worker_alloc);
            auto free_fn = reinterpret_cast<FreeFn>(alloc_vtbl[0x70 / 8]);
            free_fn(worker_alloc, inst_buf);
            free_fn(worker_alloc, bone_buf);
        }

        auto& f178 = *reinterpret_cast<std::uint32_t*>(draw_obj + 0x178);
        f178 |= (gx_state[0x78c1] != 0u) ? 0x300u : 0x100u;
    } else if (*GuestPtr<const std::uint8_t>(0x5540dd5ULL) != 0u) {
        auto& f178 = *reinterpret_cast<std::uint32_t*>(draw_obj + 0x178);
        f178 |= (gx_state[0x78c1] != 0u) ? 0x300u : 0x100u;
    }

    if (sample) t0 = __rdtsc();
    ResolveFn<FinalizeEnvFn>(0x224d020ULL)(draw_obj);
    if (sample) {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x224d020ULL, t1 - t0);
    }

    if (model_res[0x2cc] != 0u) {
        const std::uint32_t max_lod = *reinterpret_cast<const std::uint32_t*>(model_res + 0x204);
        auto& cur_lod = *reinterpret_cast<std::uint32_t*>(draw_obj + 0x018);
        if (max_lod <= cur_lod) {
            cur_lod = max_lod - 1u;
        }
        if (sample) t0 = __rdtsc();
        ResolveFn<DispatchMeshFn>(0x21cfb30ULL)(model_res, model_res + 0x210, draw_obj, count, items, 0u);
        if (sample) {
            const std::uint64_t t1 = __rdtsc();
            if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x21cfb30ULL, t1 - t0);
        }
    }

    if (!opt) {
        ResolveFn<FinalizeEnvFn>(0x0e588a0ULL)(draw_obj);
    }
}

// ============================================================================
// Batch 6 — Tiled Deferred Local Lights (`0x0ea4290`, `0x0ea4360`, `0x0ea4410`, `0x22b4660`)
// ============================================================================

void PS4_SYSV_ABI GameEngine_RecordXRaySample(std::uint64_t tag, std::uint64_t cycles) noexcept {
    // Callers from dantelion_gx already scale 1/8-sampled cycles by << 3.
    RecordCmd294SampleRaw(tag, cycles, 8ULL);
}

// [20] 0x0ea4290 (46 B) — TileLightGrid_Ctor
void PS4_SYSV_ABI GameEngine_TileLightGrid_Ctor(u8* self, void* alloc) noexcept {
    auto* g = reinterpret_cast<TileLightGrid*>(self);
    g->vtbl = ResolveVma(0x52e9360ULL) + 0x10ULL;
    g->elem_alloc = alloc;
    g->grid_alloc = alloc;
    g->tile_cnt = 0ULL;
    g->tiles = nullptr;
    g->cols = 0u;
}

// [21] 0x0ea4360 (161 B) — TileLightGrid_Dtor
void PS4_SYSV_ABI GameEngine_TileLightGrid_Dtor(u8* self) noexcept {
    auto* g = reinterpret_cast<TileLightGrid*>(self);
    g->vtbl = ResolveVma(0x52e9360ULL) + 0x10ULL;
    if (g->tiles != nullptr) {
        const std::int32_t n = static_cast<std::int32_t>(g->tile_cnt);
        for (std::int32_t i = n - 1; i >= 0; --i) {
            DlPtrVec& v = g->tiles[i];
            if (v.begin != nullptr) {
                CallFree(v.alloc, v.begin);
                v.cap = nullptr;
                v.end = nullptr;
                v.begin = nullptr;
            }
        }
        CallFree(g->grid_alloc, g->tiles);
        g->tiles = nullptr;
        g->tile_cnt = 0ULL;
    }
}

// [22] 0x0ea4410 (4,634 B) — TileLightGrid_BuildFrustumTiles
void PS4_SYSV_ABI GameEngine_TileLightGrid_BuildFrustumTiles(u8* self, void** lights,
                                                             std::uint32_t light_count, u8* cam,
                                                             const std::uint32_t* tile_size,
                                                             const std::int32_t* rect) noexcept {
    auto* g = reinterpret_cast<TileLightGrid*>(self);
    void* elem_alloc = g->elem_alloc;

    TileFrustumParams fp{};
    ComputeTileFrustumParams(cam, fp);

    const std::int32_t rx0 = rect[0];
    const std::int32_t ry0 = rect[1];
    const std::int32_t rx1 = (rect[2] != 0) ? rect[2] : fp.full_w;
    const std::int32_t ry1 = (rect[3] != 0) ? rect[3] : fp.full_h;

    const std::uint32_t tw = tile_size[0];
    const std::uint32_t th = tile_size[1];
    const std::uint32_t cols = (static_cast<std::uint32_t>(fp.full_w) + tw - 1u) / tw;
    const std::uint32_t rows = (static_cast<std::uint32_t>(fp.full_h) + th - 1u) / th;
    const std::uint32_t total_tiles = cols * rows;

    g->cols = cols;
    auto* tiles = static_cast<DlPtrVec*>(
        CallAllocAligned(g->grid_alloc, static_cast<std::size_t>(total_tiles) * sizeof(DlPtrVec), 8u));
    g->tiles = tiles;
    if (tiles != nullptr) {
        if (!NativeOptActive()) {
            using GetHeapPropsFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t);
            auto* vtbl = *reinterpret_cast<void** const*>(elem_alloc);
            auto get_props = reinterpret_cast<GetHeapPropsFn>(vtbl[0x20 / 8]);
            alignas(8) u8 props[0x28]{};
            for (std::uint32_t i = 0u; i < total_tiles; ++i) {
                get_props(props, elem_alloc, 0u);
                tiles[i].begin = nullptr;
                tiles[i].end = nullptr;
                tiles[i].cap = nullptr;
                tiles[i].alloc = elem_alloc;
            }
        } else {
            // Mode 2: skip 240x redundant GetHeapProperties vcalls on the same allocator.
            for (std::uint32_t i = 0u; i < total_tiles; ++i) {
                tiles[i].begin = nullptr;
                tiles[i].end = nullptr;
                tiles[i].cap = nullptr;
                tiles[i].alloc = elem_alloc;
            }
        }
        g->tile_cnt = static_cast<std::uint64_t>(total_tiles);
    }

    if (ry0 >= ry1) {
        return;
    }

    SmallPtrVec<256u> row_lights;
    row_lights.Init(elem_alloc);
    alignas(16) __m128 planes[8]{};
    const std::uint64_t frustum_vtbl = ResolveVma(0x52ea1f0ULL) + 0x10ULL;
    using LightCullFn = std::uint32_t(PS4_SYSV_ABI*)(void* light, void* frustum);

    const std::int32_t itw = static_cast<std::int32_t>(tw);
    const std::int32_t ith = static_cast<std::int32_t>(th);

    for (std::int32_t y = ry0; y < ry1; y += ith) {
        float y_top = 0.0f, y_bot = 0.0f;
        BuildRowPlanes(fp, y, y + ith, y_top, y_bot, planes);
        FrustumPlaneSet row_frustum{frustum_vtbl, elem_alloc, 2ULL, planes};

        row_lights.Reset();
        if (light_count > 0u) {
            if (fp.proj_type >= 2u) {
                for (std::uint32_t i = 0u; i < light_count; ++i) {
                    row_lights.Push(lights[i]);
                }
            } else {
                for (std::uint32_t i = 0u; i < light_count; ++i) {
                    void* l = lights[i];
                    auto* lvt = *reinterpret_cast<void** const*>(l);
                    if (reinterpret_cast<LightCullFn>(lvt[0])(l, &row_frustum) != 0u) {
                        row_lights.Push(l);
                    }
                }
            }
        }
        if (row_lights.Empty() || rx0 >= rx1) {
            continue;
        }

        const std::int32_t ty = y / ith;
        const std::int32_t tx0 = rx0 / itw;
        std::int32_t tile_idx = ty * static_cast<std::int32_t>(cols) + tx0;
        for (std::int32_t x = rx0; x < rx1; x += itw, ++tile_idx) {
            BuildTilePlanes(fp, x, x + itw, y_top, y_bot, planes);
            FrustumPlaneSet tile_frustum{frustum_vtbl, elem_alloc, 8ULL, planes};
            DlPtrVec& dst = g->tiles[tile_idx];
            for (void** cur = row_lights.vec.begin; cur != row_lights.vec.end; ++cur) {
                void* l = *cur;
                if (fp.proj_type >= 2u) {
                    DlPtrVecPush(dst, l);
                } else {
                    auto* lvt = *reinterpret_cast<void** const*>(l);
                    if (reinterpret_cast<LightCullFn>(lvt[0])(l, &tile_frustum) != 0u) {
                        DlPtrVecPush(dst, l);
                    }
                }
            }
        }
    }

    row_lights.Destroy();
}

// [23] 0x22b4660 (5,292 B) — LocalLight_DrawTileRect
void PS4_SYSV_ABI GameEngine_LocalLight_DrawTileRect(u8* pass_ctx, u8* job_desc) noexcept {
    const bool opt = NativeOptActive();
    const bool xray = Cmd294XRayEnabled();

    u8* light_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
    void** lights = *reinterpret_cast<void***>(job_desc + 0x00);
    const std::uint32_t light_count = *reinterpret_cast<const std::uint32_t*>(job_desc + 0x08);
    std::int32_t rect[4];
    std::memcpy(rect, job_desc + 0x0c, sizeof(rect));
    const std::uint32_t pass_mode = *reinterpret_cast<const std::uint32_t*>(job_desc + 0x1c);

    u8* cmd_ctx = *reinterpret_cast<u8**>(pass_ctx + 0x430);
    u8* tex_holder = *reinterpret_cast<u8**>(light_mgr + 0x6078);
    u8* cam = *reinterpret_cast<u8**>(pass_ctx + 0x3f8);

    const std::int32_t pad = *reinterpret_cast<const std::int32_t*>(cam + 0x78);
    const std::int32_t full_w = *reinterpret_cast<const std::int32_t*>(cam + 0x7c) + pad * 2;
    const std::int32_t full_h = *reinterpret_cast<const std::int32_t*>(cam + 0x80) + pad * 2;

    // Build 13-float4 (208 B) tiled lighting constant buffer (sub_22b4660 L26..L213).
    alignas(16) __m128 cb[13];
    InvertMatrix4x4Transpose(reinterpret_cast<const float*>(pass_ctx + 0x50), &cb[0]);

    // Transpose first 3 columns of view/world matrix at pass_ctx + 0x10..0x40.
    {
        const __m128 r0 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0x10));
        const __m128 r1 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0x20));
        const __m128 r2 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0x30));
        const __m128 r3 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0x40));
        const __m128 t0 = _mm_movelh_ps(r0, r1);
        const __m128 t1 = _mm_movehl_ps(r1, r0);
        const __m128 t2 = _mm_movelh_ps(r2, r3);
        const __m128 t3 = _mm_movehl_ps(r3, r2);
        cb[4] = _mm_shuffle_ps(t0, t2, 0x88);
        cb[5] = _mm_shuffle_ps(t0, t2, 0xdd);
        cb[6] = _mm_shuffle_ps(t1, t3, 0x88);
    }

    const float fw = static_cast<float>(static_cast<std::uint32_t>(full_w));
    const float fh = static_cast<float>(static_cast<std::uint32_t>(full_h));
    cb[7] = _mm_setr_ps(fw, fh, 1.0f / fw, 1.0f / fh);

    // Transpose 4x4 matrix at pass_ctx + 0xd0..0x100.
    {
        const __m128 r0 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0xd0));
        const __m128 r1 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0xe0));
        const __m128 r2 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0xf0));
        const __m128 r3 = _mm_loadu_ps(reinterpret_cast<const float*>(pass_ctx + 0x100));
        const __m128 t0 = _mm_movelh_ps(r0, r1);
        const __m128 t1 = _mm_movehl_ps(r1, r0);
        const __m128 t2 = _mm_movelh_ps(r2, r3);
        const __m128 t3 = _mm_movehl_ps(r3, r2);
        cb[8] = _mm_shuffle_ps(t0, t2, 0x88);
        cb[9] = _mm_shuffle_ps(t0, t2, 0xdd);
        cb[10] = _mm_shuffle_ps(t1, t3, 0x88);
        cb[11] = _mm_shuffle_ps(t1, t3, 0xdd);
    }

    cb[12] = _mm_setr_ps(*reinterpret_cast<const float*>(light_mgr + 0x7670), 0.0f, 0.0f, 0.0f);

    // Upload CB & bind to PS slot 0 (sub_22b4660 L214..L265).
    using UpdateSubresFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                               const void*, std::uint32_t, std::uint32_t);
    u8* cb_res = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(light_mgr + 0x6678));
    if (cb_res != nullptr) {
        u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        ResolveFn<UpdateSubresFn>(0x2168a20ULL)(gnm_ctx, gnm_ctx + 0xb730, cb_res, 0u, 0u, cb, 0u,
                                                0u);
        cb_res = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(light_mgr + 0x6678));
    }
    *reinterpret_cast<u8**>(cmd_ctx + 0x968) = cb_res;
    *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9d8) = 0u;
    if (*reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9dc) < 1u) {
        *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9dc) = 1u;
    }
    {
        u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        *reinterpret_cast<std::uint64_t*>(gnm_ctx + 0x1978) |= 0x10000ULL;
        MarkGnmResourceUsage(cb_res, 0x100001ULL);
        *reinterpret_cast<u8**>(gnm_ctx + 0xd528) = cb_res;
    }

    // Bind default depth/rasterizer states & call sub_22b01a0 (L266..L280).
    u8* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
    u8* state_tbl = *reinterpret_cast<u8**>(gx_dev + 0x250);
    {
        void* ds = *reinterpret_cast<void**>(state_tbl + 0x1d0);
        void* rs = *reinterpret_cast<void**>(state_tbl + 0x208);
        *reinterpret_cast<void**>(cmd_ctx + 0x210) = ds;
        cmd_ctx[0x218] = 0xFFu;
        u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        *reinterpret_cast<void**>(gnm_ctx + 0xbc08) = ds;
        gnm_ctx[0xbcb4] = 0xFFu;
        *reinterpret_cast<void**>(cmd_ctx + 0x258) = rs;
        *reinterpret_cast<void**>(gnm_ctx + 0xb970) = rs;
        using SetupLightsStateFn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<SetupLightsStateFn>(0x22b01a0ULL)(rs, cmd_ctx);
    }

    // Push depth-stencil stack, save scissors, push rasterizer stack (L281..L326).
    {
        u8* cc = *reinterpret_cast<u8**>(pass_ctx + 0x430);
        const std::size_t ds_idx = cc[0x2091];
        *reinterpret_cast<void**>(cc + ds_idx * 16u + 0x1f10) = *reinterpret_cast<void**>(cc + 0x210);
        cc[ds_idx * 16u + 0x1f18] = cc[0x218];
        cc[0x2091] = static_cast<u8>(ds_idx + 1u);
    }

    const std::uint32_t saved_sc_cnt = *reinterpret_cast<const std::uint32_t*>(cmd_ctx + 0x18c);
    alignas(16) u8 saved_scissors[0x100]{};
    const std::size_t saved_sc_bytes = static_cast<std::size_t>(saved_sc_cnt) << 4u;
    if (saved_sc_bytes > 0u) {
        std::memcpy(saved_scissors, cmd_ctx + 0x190,
                    std::min<std::size_t>(saved_sc_bytes, sizeof(saved_scissors)));
    }

    {
        u8* cc = *reinterpret_cast<u8**>(pass_ctx + 0x430);
        const std::size_t rs_idx = cc[0x2090];
        *reinterpret_cast<void**>(cc + rs_idx * 8u + 0x1ed0) = *reinterpret_cast<void**>(cc + 0x258);
        cc[0x2090] = static_cast<u8>(rs_idx + 1u);
    }

    {
        void* rs220 = *reinterpret_cast<void**>(*reinterpret_cast<u8**>(gx_dev + 0x250) + 0x220);
        *reinterpret_cast<void**>(cmd_ctx + 0x258) = rs220;
        u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        *reinterpret_cast<void**>(gnm_ctx + 0xb970) = rs220;

        void* srv688 = *reinterpret_cast<void**>(tex_holder + 0x688);
        *reinterpret_cast<void**>(cmd_ctx + 0x798) = srv688;
        std::uint32_t& min_s = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x960);
        if (min_s > 2u) min_s = 2u;
        std::uint32_t& max_s = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x964);
        if (max_s < 3u) max_s = 3u;
        gnm_ctx[0x1968] |= 4u;
        *reinterpret_cast<void**>(gnm_ctx + 0xd138) = srv688;
    }

    // Worker scratch allocator from guest TLS [0x53e4658] + 0xc8.
    u8* tls_owner = *GuestTlsSlot<u8*>(0x53e4658ULL);
    void* scratch_alloc = tls_owner + 0xc8;

    std::uint32_t tile_size[2];
    std::memcpy(tile_size, light_mgr + 0x78a8, 8u);
    const std::int32_t itw = static_cast<std::int32_t>(tile_size[0]);
    const std::int32_t ith = static_cast<std::int32_t>(tile_size[1]);

    using MarkScissorFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t);
    using DrawBucketFn = void(PS4_SYSV_ABI*)(u8* mgr, u8* pctx, DlPtrVec* vec, u8* shader_desc);
    const auto fn_mark_sc = ResolveFn<MarkScissorFn>(0x26d3360ULL);
    const auto fn_draw_a = ResolveFn<DrawBucketFn>(0x22bc720ULL);
    const auto fn_draw_b = ResolveFn<DrawBucketFn>(0x22bd110ULL);
    const auto fn_draw_c = ResolveFn<DrawBucketFn>(0x22bdb00ULL);
    const auto fn_draw_d = ResolveFn<DrawBucketFn>(0x22be4f0ULL);

    std::uint64_t cyc_cull = 0ULL;
    std::uint64_t cyc_draw_a = 0ULL;
    std::uint64_t cyc_draw_b = 0ULL;
    std::uint64_t cyc_draw_c = 0ULL;
    std::uint64_t cyc_draw_d = 0ULL;

    auto dispatch_tile_buckets = [&](std::int32_t x, std::int32_t y, SmallPtrVec<64u> b[7]) noexcept {
        std::int32_t sc[4] = {
            x,
            y,
            (x + itw <= full_w) ? (x + itw) : full_w,
            (y + ith <= full_h) ? (y + ith) : full_h,
        };
        std::uint32_t& sc_cnt = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x18c);
        if (sc_cnt <= 1u) sc_cnt = 1u;
        std::memcpy(cmd_ctx + 0x190, sc, 16u);
        u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        fn_mark_sc(gnm_ctx + 0xb528, 1u);
        *reinterpret_cast<std::uint32_t*>(gnm_ctx + 0xbbfc) = 1u;
        std::memcpy(gnm_ctx + 0xbaf8, sc, 16u);

        auto call_a = [&](DlPtrVec& v, std::size_t off) noexcept {
            if (opt && v.begin == v.end) return;
            const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
            fn_draw_a(light_mgr, pass_ctx, &v, light_mgr + off);
            if (xray) cyc_draw_a += (__rdtsc() - t0);
        };
        auto call_b = [&](DlPtrVec& v, std::size_t off) noexcept {
            if (opt && v.begin == v.end) return;
            const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
            fn_draw_b(light_mgr, pass_ctx, &v, light_mgr + off);
            if (xray) cyc_draw_b += (__rdtsc() - t0);
        };
        auto call_c = [&](DlPtrVec& v, std::size_t off) noexcept {
            if (opt && v.begin == v.end) return;
            const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
            fn_draw_c(light_mgr, pass_ctx, &v, light_mgr + off);
            if (xray) cyc_draw_c += (__rdtsc() - t0);
        };
        auto call_d = [&](DlPtrVec& v, std::size_t off) noexcept {
            if (opt && v.begin == v.end) return;
            const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
            fn_draw_d(light_mgr, pass_ctx, &v, light_mgr + off);
            if (xray) cyc_draw_d += (__rdtsc() - t0);
        };

        if (pass_mode == 2u) {
            const bool m2 = (job_desc[0x20] != 0u);
            call_a(b[0].vec, m2 ? 0x6330u : 0x6230u);
            call_b(b[1].vec, m2 ? 0x6390u : 0x6290u);
            call_a(b[4].vec, m2 ? 0x63b0u : 0x62b0u);
            call_b(b[5].vec, m2 ? 0x6410u : 0x6310u);
            call_c(b[2].vec, m2 ? 0x64b0u : 0x6470u);
            call_c(b[3].vec, m2 ? 0x64d0u : 0x6490u);
            call_d(b[6].vec, m2 ? 0x6510u : 0x64f0u);
        } else {
            const bool p15b0 = (*reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x15b0) != 0u);
            call_a(b[0].vec, p15b0 ? 0x6130u : 0x60b0u);
            call_b(b[1].vec, p15b0 ? 0x6190u : 0x6110u);
            if (!p15b0) {
                call_a(b[4].vec, 0x61b0u);
                call_b(b[5].vec, 0x6210u);
            }
            call_c(b[2].vec, 0x6430u);
            call_c(b[3].vec, 0x6450u);
        }
    };

    auto classify_light = [](void* l, SmallPtrVec<64u> b[7]) noexcept {
        const std::uint32_t t = *reinterpret_cast<const std::uint32_t*>(static_cast<const u8*>(l) + 0x14) - 0x65u;
        switch (t) {
        case 0u: b[0].Push(l); break; // 0x65
        case 1u: b[1].Push(l); break; // 0x66
        case 2u:
        case 7u: b[2].Push(l); break; // 0x67, 0x6c
        case 3u:
        case 8u: b[3].Push(l); break; // 0x68, 0x6d
        case 4u: b[6].Push(l); break; // 0x69
        case 5u: b[4].Push(l); break; // 0x6a
        case 6u: b[5].Push(l); break; // 0x6b
        default: break;
        }
    };

    SmallPtrVec<64u> buckets[7];
    for (auto& bk : buckets) {
        bk.Init(scratch_alloc);
    }

    if (opt) {
        // Mode 2: 100% zero-heap-alloc fused tile frustum cull + bucket dispatch.
        // Eliminates the 240-tile full-screen grid alloc/free, 240x GetHeapProperties vcalls,
        // per-row/per-tile FrustumPlaneSet heap allocs, and 7 TLSF bucket vector allocs.
        if (rect[1] < rect[3] && rect[0] < rect[2] && light_count > 0u) {
            TileFrustumParams fp{};
            ComputeTileFrustumParams(cam, fp);
            SmallPtrVec<256u> row_lights;
            row_lights.Init(scratch_alloc);
            alignas(16) __m128 planes[8]{};
            const std::uint64_t frustum_vtbl = ResolveVma(0x52ea1f0ULL) + 0x10ULL;
            using LightCullFn = std::uint32_t(PS4_SYSV_ABI*)(void*, void*);

            for (std::int32_t y = rect[1]; y < rect[3]; y += ith) {
                const std::uint64_t tc0 = xray ? __rdtsc() : 0ULL;
                float y_top = 0.0f, y_bot = 0.0f;
                BuildRowPlanes(fp, y, y + ith, y_top, y_bot, planes);
                FrustumPlaneSet row_frustum{frustum_vtbl, scratch_alloc, 2ULL, planes};
                row_lights.Reset();
                if (fp.proj_type >= 2u) {
                    for (std::uint32_t i = 0u; i < light_count; ++i) {
                        row_lights.Push(lights[i]);
                    }
                } else {
                    for (std::uint32_t i = 0u; i < light_count; ++i) {
                        void* l = lights[i];
                        auto* lvt = *reinterpret_cast<void** const*>(l);
                        if (reinterpret_cast<LightCullFn>(lvt[0])(l, &row_frustum) != 0u) {
                            row_lights.Push(l);
                        }
                    }
                }
                if (xray) cyc_cull += (__rdtsc() - tc0);
                if (row_lights.Empty()) {
                    continue;
                }

                for (std::int32_t x = rect[0]; x < rect[2]; x += itw) {
                    const std::uint64_t tt0 = xray ? __rdtsc() : 0ULL;
                    BuildTilePlanes(fp, x, x + itw, y_top, y_bot, planes);
                    FrustumPlaneSet tile_frustum{frustum_vtbl, scratch_alloc, 8ULL, planes};
                    for (auto& bk : buckets) bk.Reset();
                    bool any_light = false;
                    for (void** cur = row_lights.vec.begin; cur != row_lights.vec.end; ++cur) {
                        void* l = *cur;
                        bool hit = (fp.proj_type >= 2u);
                        if (!hit) {
                            auto* lvt = *reinterpret_cast<void** const*>(l);
                            hit = (reinterpret_cast<LightCullFn>(lvt[0])(l, &tile_frustum) != 0u);
                        }
                        if (hit) {
                            any_light = true;
                            classify_light(l, buckets);
                        }
                    }
                    if (xray) cyc_cull += (__rdtsc() - tt0);
                    if (any_light) {
                        dispatch_tile_buckets(x, y, buckets);
                    }
                }
            }
            row_lights.Destroy();
        }
    } else {
        // Mode 1: exact 1:1 PS4 path via TileLightGrid (0x0ea4290 -> 0x0ea4410 -> 0x0ea4360).
        alignas(16) TileLightGrid grid{};
        GameEngine_TileLightGrid_Ctor(reinterpret_cast<u8*>(&grid), scratch_alloc);
        const std::uint64_t tc0 = xray ? __rdtsc() : 0ULL;
        GameEngine_TileLightGrid_BuildFrustumTiles(reinterpret_cast<u8*>(&grid), lights,
                                                   light_count, cam, tile_size, rect);
        if (xray) cyc_cull += (__rdtsc() - tc0);
        if (rect[1] < rect[3]) {
            std::int32_t ty = rect[1] / ith;
            for (std::int32_t y = rect[1]; y < rect[3]; y += ith, ++ty) {
                if (rect[0] >= rect[2]) continue;
                std::int32_t tx = rect[0] / itw;
                for (std::int32_t x = rect[0]; x < rect[2]; x += itw, ++tx) {
                    const DlPtrVec& tv = grid.tiles[ty * static_cast<std::int32_t>(grid.cols) + tx];
                    if (tv.begin == tv.end) continue;
                    for (auto& bk : buckets) bk.Reset();
                    for (void** cur = tv.begin; cur != tv.end; ++cur) {
                        classify_light(*cur, buckets);
                    }
                    dispatch_tile_buckets(x, y, buckets);
                }
            }
        }
        GameEngine_TileLightGrid_Dtor(reinterpret_cast<u8*>(&grid));
    }

    for (auto& bk : buckets) {
        bk.Destroy();
    }

    if (xray) [[unlikely]] {
        if (cyc_cull)   RecordCmd294SampleRaw((0x05ULL << 56u) | 0x0ea4410ULL, cyc_cull, 1ULL);
        if (cyc_draw_a) RecordCmd294SampleRaw((0x05ULL << 56u) | 0x22bc720ULL, cyc_draw_a, 1ULL);
        if (cyc_draw_b) RecordCmd294SampleRaw((0x05ULL << 56u) | 0x22bd110ULL, cyc_draw_b, 1ULL);
        if (cyc_draw_c) RecordCmd294SampleRaw((0x05ULL << 56u) | 0x22bdb00ULL, cyc_draw_c, 1ULL);
        if (cyc_draw_d) RecordCmd294SampleRaw((0x05ULL << 56u) | 0x22be4f0ULL, cyc_draw_d, 1ULL);
    }

    // Restore scissors, rasterizer stack, and depth-stencil stack (L1013..L1058).
    {
        std::uint32_t& sc_cnt = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x18c);
        if (sc_cnt <= saved_sc_cnt) sc_cnt = saved_sc_cnt;
        if (saved_sc_bytes > 0u) {
            std::memcpy(cmd_ctx + 0x190, saved_scissors,
                        std::min<std::size_t>(saved_sc_bytes, sizeof(saved_scissors)));
        }
        u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        fn_mark_sc(gnm_ctx + 0xb528, saved_sc_cnt);
        *reinterpret_cast<std::uint32_t*>(gnm_ctx + 0xbbfc) = saved_sc_cnt;
        if (saved_sc_cnt != 0u) {
            std::memcpy(gnm_ctx + 0xbaf8, saved_scissors,
                        std::min<std::size_t>(saved_sc_bytes, sizeof(saved_scissors)));
        }
    }
    {
        u8* cc = *reinterpret_cast<u8**>(pass_ctx + 0x430);
        const u8 rs_idx = static_cast<u8>(cc[0x2090] - 1u);
        cc[0x2090] = rs_idx;
        void* rs = *reinterpret_cast<void**>(cc + static_cast<std::size_t>(rs_idx) * 8u + 0x1ed0);
        *reinterpret_cast<void**>(cc + 0x258) = rs;
        u8* gnm_ctx = *reinterpret_cast<u8**>(cc + 0x08);
        *reinterpret_cast<void**>(gnm_ctx + 0xb970) = rs;
    }
    {
        u8* cc = *reinterpret_cast<u8**>(pass_ctx + 0x430);
        const u8 ds_idx = static_cast<u8>(cc[0x2091] - 1u);
        cc[0x2091] = ds_idx;
        const std::size_t off = static_cast<std::size_t>(ds_idx) * 16u;
        void* ds = *reinterpret_cast<void**>(cc + off + 0x1f10);
        const u8 sr = cc[off + 0x1f18];
        *reinterpret_cast<void**>(cc + 0x210) = ds;
        cc[0x218] = sr;
        u8* gnm_ctx = *reinterpret_cast<u8**>(cc + 0x08);
        *reinterpret_cast<void**>(gnm_ctx + 0xbc08) = ds;
        gnm_ctx[0xbcb4] = sr;
    }
}

// ============================================================================
// Batch 7 — EnvProbeMap (`0x0e2e460`), ModelDraw Env/Lighting (`0x2253970`),
//           SFX Draw Context Init (`0x0f16a90`) & Dispatch (`0x0f1cc90`)
// ============================================================================

// [24] 0x0e2e460 (548 B) — EnvProbeMap_Lookup (zero-ldiv Dinkumware u64 hash lookup)
void* PS4_SYSV_ABI GameEngine_EnvProbeMap_Lookup(u8* map_obj, const std::uint64_t* key_ptr) noexcept {
    return EnvProbeMapLookupImpl(map_obj, *key_ptr);
}

// [25] 0x2253970 (4,131 B) — ModelDraw_UpdateEnvAndLightingCBs
void PS4_SYSV_ABI GameEngine_ModelDraw_UpdateEnvAndLightingCBs(std::uint32_t inst_idx, u8* draw_obj,
                                                               u8* render_ctx, u8* pass_state,
                                                               u8* item, u8* param,
                                                               std::uint32_t arg6,
                                                               u8* out_inst_row,
                                                               u8* out_bone_dst) noexcept {
    const bool opt = NativeOptActive();
    const bool xray =
        Cmd294XRayEnabled() &&
        (((inst_idx ^ g_cmd294_seed.load(std::memory_order_relaxed)) & 7u) == 0u);
    std::uint64_t cyc_upd = 0ULL;
    const std::uint64_t t_start = xray ? __rdtsc() : 0ULL;

    u8* cmd_ctx = *reinterpret_cast<u8**>(render_ctx + 0x440);
    u8* light_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
    u8* env_mgr = *reinterpret_cast<u8**>(light_mgr + 0x6070);
    u8* item_env = *reinterpret_cast<u8**>(item + 0xe0);

    using UpdateSubresFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                               const void*, std::uint32_t, std::uint32_t);
    const auto fn_update = ResolveFn<UpdateSubresFn>(0x2168a20ULL);
    auto timed_update = [&](void* gnm_ctx, void* cb_res, const void* src) noexcept {
        const std::uint64_t tu0 = xray ? __rdtsc() : 0ULL;
        fn_update(gnm_ctx, static_cast<u8*>(gnm_ctx) + 0xb730, cb_res, 0u, 0u, src, 0u, 0u);
        if (xray) cyc_upd += (__rdtsc() - tu0);
    };

    const std::uint32_t param_mode = *reinterpret_cast<const std::uint32_t*>(param);
    if (param_mode <= 6u && ((0x71u >> param_mode) & 1u) != 0u) {
        alignas(16) __m128 sh[3];
        __m128 vec50 = _mm_set1_ps(1.0f);
        float val40 = 1.0f;

        u8* d30 = *reinterpret_cast<u8**>(draw_obj + 0x30);
        if (env_mgr[0x1330] != 0u) {
            sh[0] = _mm_load_ps(reinterpret_cast<const float*>(env_mgr + 0x170));
            sh[1] = _mm_load_ps(reinterpret_cast<const float*>(env_mgr + 0x180));
            sh[2] = _mm_load_ps(reinterpret_cast<const float*>(env_mgr + 0x190));
        } else {
            u8* bank_host = *reinterpret_cast<u8**>(light_mgr + 0x5880);
            const auto* k_a = reinterpret_cast<const std::uint32_t*>(item_env + 0x108);
            const auto* k_b = reinterpret_cast<const std::uint32_t*>(item_env + 0x110);
            const float blend_t = *reinterpret_cast<const float*>(item_env + 0x118);

            u8* cached_a = nullptr;
            u8* cached_b = nullptr;
            if (d30 != nullptr && d30[0x170] != 0u) {
                sh[0] = _mm_loadu_ps(reinterpret_cast<const float*>(d30 + 0x130));
                sh[1] = _mm_loadu_ps(reinterpret_cast<const float*>(d30 + 0x140));
                sh[2] = _mm_loadu_ps(reinterpret_cast<const float*>(d30 + 0x150));
                vec50 = _mm_set1_ps(*reinterpret_cast<const float*>(d30 + 0x16c));
            } else {
                cached_a = static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_a));
                cached_b = static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_b));
                const __m128 vt = _mm_set1_ps(blend_t);
                const __m128 a0 = _mm_load_ps(reinterpret_cast<const float*>(cached_a + 0x250));
                const __m128 a1 = _mm_load_ps(reinterpret_cast<const float*>(cached_a + 0x260));
                const __m128 a2 = _mm_load_ps(reinterpret_cast<const float*>(cached_a + 0x270));
                const __m128 b0 = _mm_load_ps(reinterpret_cast<const float*>(cached_b + 0x250));
                const __m128 b1 = _mm_load_ps(reinterpret_cast<const float*>(cached_b + 0x260));
                const __m128 b2 = _mm_load_ps(reinterpret_cast<const float*>(cached_b + 0x270));
                sh[0] = _mm_add_ps(a0, _mm_mul_ps(vt, _mm_sub_ps(b0, a0)));
                sh[1] = _mm_add_ps(a1, _mm_mul_ps(vt, _mm_sub_ps(b1, a1)));
                sh[2] = _mm_add_ps(a2, _mm_mul_ps(vt, _mm_sub_ps(b2, a2)));
            }

            // Mode 2 reuses cached_a/cached_b instead of re-hashing both nested maps a second time.
            constexpr float kEps = 1.1920928955078125e-7f; // 0x4929ab4
            if (blend_t <= kEps) {
                u8* p = (opt && cached_a) ? cached_a
                                          : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_a));
                val40 = *reinterpret_cast<const float*>(p + 0x280);
            } else if (blend_t >= 1.0f) {
                u8* p = (opt && cached_b) ? cached_b
                                          : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_b));
                val40 = *reinterpret_cast<const float*>(p + 0x280);
            } else {
                u8* pa = (opt && cached_a) ? cached_a
                                           : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_a));
                u8* pb = (opt && cached_b) ? cached_b
                                           : static_cast<u8*>(NestedBankLookupImpl<0x318u, 0x670u>(bank_host, k_b));
                const float fa = *reinterpret_cast<const float*>(pa + 0x280);
                const float fb = *reinterpret_cast<const float*>(pb + 0x280);
                val40 = fa + blend_t * (fb - fa);
            }
        }

        // Check if any material on param+0x178 needs forward local light CB (L179..L472).
        bool needs_fwd_lights = false;
        u8* mat_owner = *reinterpret_cast<u8**>(param + 0x178);
        if (mat_owner != nullptr) {
            const std::size_t mat_cnt =
                static_cast<std::size_t>(*reinterpret_cast<const u8* const*>(mat_owner + 0x228) -
                                         *reinterpret_cast<const u8* const*>(mat_owner + 0x220)) >>
                3u;
            u8* mat_resolver = mat_owner + 0x210;
            using GetMatFn = u8*(PS4_SYSV_ABI*)(void*, std::uint32_t);
            for (std::uint32_t mi = 0u; mi < static_cast<std::uint32_t>(mat_cnt); ++mi) {
                auto* rvt = *reinterpret_cast<void** const*>(mat_resolver);
                u8* m = reinterpret_cast<GetMatFn>(rvt[0x18 / 8])(mat_resolver, mi);
                if (m[0x2f] != 0u) {
                    needs_fwd_lights = true;
                    break;
                }
            }
        }

        alignas(32) u8 fwd_cb[0x110]{};
        if (needs_fwd_lights) {
            alignas(16) struct FwdFilter {
                std::uint64_t vtbl;
                std::uint64_t pad08;
                __m128 sphere;
            } filt{};
            filt.vtbl = ResolveVma(0x53623d0ULL) + 0x10ULL;
            u8* cam = *reinterpret_cast<u8**>(render_ctx + 0x3f8);
            const __m128 cam_pos = _mm_load_ps(reinterpret_cast<const float*>(cam + 0x30));
            const __m128 xyz_mask = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
            filt.sphere = _mm_or_ps(_mm_and_ps(cam_pos, xyz_mask), _mm_setr_ps(0.0f, 0.0f, 0.0f, 1000.0f));

            alignas(16) u8 collector[0x50]{};
            std::uint64_t coll_flag = 0x0000000100000001ULL;
            void* sys_heap = *GuestPtr<void*>(0x5540688ULL);
            using CollCtorFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t, void*);
            using CollDtorFn = void(PS4_SYSV_ABI*)(void*);
            ResolveFn<CollCtorFn>(0x0ea5ad0ULL)(collector, sys_heap, &filt, 4u, 0xFFFFFFFFu, &coll_flag);

            u8* light_list = *reinterpret_cast<u8**>(light_mgr + 0x5870);
            auto** lb = *reinterpret_cast<u8***>(light_list + 0x18);
            auto** le = *reinterpret_cast<u8***>(light_list + 0x20);
            const std::uint32_t cmask = *reinterpret_cast<const std::uint32_t*>(collector + 0x08);
            using CollVisitFn = std::uint8_t(PS4_SYSV_ABI*)(void*, u8*);
            for (; lb != le; ++lb) {
                u8* l = *lb;
                if (l[0xb2] != 0u && l[0xb0] != 0u &&
                    (*reinterpret_cast<const std::uint32_t*>(l + 0xa0) & cmask) != 0u) {
                    auto* cvt = *reinterpret_cast<void** const*>(collector);
                    if (reinterpret_cast<CollVisitFn>(cvt[0x20 / 8])(collector, l) == 0u) {
                        break;
                    }
                }
            }

            auto** picked_b = *reinterpret_cast<void***>(collector + 0x28);
            auto** picked_e = *reinterpret_cast<void***>(collector + 0x30);
            const std::uint32_t picked_n = static_cast<std::uint32_t>(picked_e - picked_b);
            *reinterpret_cast<std::uint32_t*>(fwd_cb + 0x00) = picked_n;

            using PackLightFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, float);
            const auto fn_pack = ResolveFn<PackLightFn>(0x0ea0610ULL);
            alignas(16) u8 packed[0xc0]{};
            u8* dst_slot = fwd_cb + 0x10;
            for (void** cur = picked_b; cur != picked_e; ++cur, dst_slot += 0x40) {
                fn_pack(packed, *cur, render_ctx, 1u, 1.0f);
                std::memcpy(dst_slot + 0x00, packed + 0x20, 16u);
                std::memcpy(dst_slot + 0x10, packed + 0x30, 16u);
                std::memcpy(dst_slot + 0x20, packed + 0x40, 16u);
                const float f0 = *reinterpret_cast<const float*>(packed + 0x90);
                const float f1 = *reinterpret_cast<const float*>(packed + 0x94);
                const __m128 fv = _mm_setr_ps(f0, f1, 0.0f, 0.0f);
                _mm_store_ps(reinterpret_cast<float*>(dst_slot + 0x30), fv);
            }

            u8* fwd_res = *reinterpret_cast<u8**>(env_mgr + 0x2a8);
            u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
            timed_update(gnm_ctx, fwd_res, fwd_cb);
            *reinterpret_cast<u8**>(cmd_ctx + 0x9c8) = fwd_res;
            std::uint32_t& min_c = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9d8);
            if (min_c > 0xcu) min_c = 0xcu;
            std::uint32_t& max_c = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9dc);
            if (max_c < 0xdu) max_c = 0xdu;
            *reinterpret_cast<std::uint64_t*>(gnm_ctx + 0x1978) |= 0x10000000ULL;
            MarkGnmResourceUsage(fwd_res, 0x101000ULL);
            *reinterpret_cast<u8**>(gnm_ctx + 0xd588) = fwd_res;

            ResolveFn<CollDtorFn>(0x0ea5bc0ULL)(collector);
        } else {
            u8* fwd_res = *reinterpret_cast<u8**>(env_mgr + 0x2a8);
            u8* gnm_ctx = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
            timed_update(gnm_ctx, fwd_res, fwd_cb);
            *reinterpret_cast<u8**>(cmd_ctx + 0x9c8) = fwd_res;
            std::uint32_t& min_c = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9d8);
            if (min_c > 0xcu) min_c = 0xcu;
            std::uint32_t& max_c = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9dc);
            if (max_c < 0xdu) max_c = 0xdu;
            *reinterpret_cast<std::uint64_t*>(gnm_ctx + 0x1978) |= 0x10000000ULL;
            MarkGnmResourceUsage(fwd_res, 0x101000ULL);
            *reinterpret_cast<u8**>(gnm_ctx + 0xd588) = fwd_res;
        }

        // Upload SH CB (rbx + inst_idx*8 + 0x6d0) & fill out_inst_row +0x90..+0xc0 (L473..L508).
        void* sh_res = *reinterpret_cast<void**>(env_mgr + static_cast<std::size_t>(inst_idx) * 8u + 0x6d0);
        timed_update(*reinterpret_cast<void**>(cmd_ctx + 0x08), sh_res, sh);
        if (out_inst_row != nullptr) {
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x90), sh[0]);
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0xa0), sh[1]);
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0xb0), sh[2]);
            const __m128 ones = _mm_set1_ps(1.0f);
            const __m128 neg_ones = _mm_set1_ps(-1.0f);
            const __m128 c0 = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(val40), _mm_add_ps(vec50, neg_ones)), ones);
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0xc0), c0);
        }
    }

    // Material override flag on draw_obj + 0x30 (L511..L538).
    if (u8* d30 = *reinterpret_cast<u8**>(draw_obj + 0x30)) {
        if (d30[0xd1] != 0u) {
            u8* p178 = *reinterpret_cast<u8**>(param + 0x178);
            if (p178[0x256] != 0u || p178[0x24c] != 0u) {
                draw_obj[0x48] = 1u;
            }
            *reinterpret_cast<void**>(draw_obj + 0x40) = nullptr;
        } else {
            pass_state[0xf4] = 1u;
            draw_obj[0x48] = 0u;
            *reinterpret_cast<void**>(draw_obj + 0x40) = d30 + 0x98;
        }
    }

    // Build 0x290-byte per-instance object CB (L539..L801).
    alignas(32) u8 obj_cb[0x290];
    std::memset(obj_cb + 0x260, 0, 0x30u);
    std::memcpy(obj_cb + 0x00, item + 0x80, 0x60u);
    std::memcpy(obj_cb + 0x60, item_env + 0x50, 0x10u);
    std::memcpy(obj_cb + 0x70, render_ctx + 0x1a90, 0x10u);

    if (u8* p180 = *reinterpret_cast<u8**>(param + 0x180)) {
        if (p180[0x3b0] != 0u) {
            std::memcpy(obj_cb + 0x80, p180 + 0x1f0, 0x1c0u);
        }
        if (p180[0x3c0] != 0u) {
            u8* sub3b8 = *reinterpret_cast<u8**>(p180 + 0x3b8);
            if (sub3b8 != nullptr) {
                alignas(32) u8 tmp48[0x30]{};
                using FillSubFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
                auto* svt = *reinterpret_cast<void** const*>(sub3b8);
                reinterpret_cast<FillSubFn>(svt[0x08 / 8])(tmp48, sub3b8,
                                                           *reinterpret_cast<void**>(render_ctx + 0x3f8));
                std::memcpy(obj_cb + 0x260, tmp48, 0x30u);
                using GetPtrFn = void*(PS4_SYSV_ABI*)(void*);
                p180 = *reinterpret_cast<u8**>(param + 0x180);
                sub3b8 = *reinterpret_cast<u8**>(p180 + 0x3b8);
                void* p_val = sub3b8 ? reinterpret_cast<GetPtrFn>((*reinterpret_cast<void** const*>(sub3b8))[0])(sub3b8) : nullptr;
                *reinterpret_cast<void**>(pass_state + 0x1a8) = p_val;
            } else {
                std::memset(obj_cb + 0x260, 0, 0x30u);
                *reinterpret_cast<void**>(pass_state + 0x1a8) = nullptr;
            }
            pass_state[0xf5] = 1u;
        }
    }

    *reinterpret_cast<std::uint32_t*>(obj_cb + 0x240) = arg6;

    __m128 vec430 = _mm_setzero_ps();
    if ((item_env[0xa4] & 2u) != 0u) {
        alignas(16) __m128 inv_t[4];
        InvertMatrix4x4Transpose(reinterpret_cast<const float*>(render_ctx + 0x90), inv_t);
        const __m128 v = _mm_loadu_ps(reinterpret_cast<const float*>(item_env + 0xf0));
        const __m128 vx = _mm_shuffle_ps(v, v, 0x00);
        const __m128 vy = _mm_shuffle_ps(v, v, 0x55);
        const __m128 vz = _mm_shuffle_ps(v, v, 0xaa);
        const __m128 vw = _mm_shuffle_ps(v, v, 0xff);
        vec430 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, inv_t[0]), _mm_mul_ps(vy, inv_t[1])),
                            _mm_add_ps(_mm_mul_ps(vz, inv_t[2]), _mm_mul_ps(vw, inv_t[3])));
    }
    _mm_store_ps(reinterpret_cast<float*>(obj_cb + 0x250), vec430);

    void* obj_res = *reinterpret_cast<void**>(env_mgr + static_cast<std::size_t>(inst_idx) * 8u + 0xad0);
    timed_update(*reinterpret_cast<void**>(cmd_ctx + 0x08), obj_res, obj_cb);

    // Fill out_inst_row (+0x00..+0x8f) & copy bone palette to out_bone_dst (L802..L910).
    if (out_inst_row != nullptr) {
        u8* skin = *reinterpret_cast<u8**>(item + 0x08);
        const float* skin_mat = nullptr;
        if (skin != nullptr) {
            u8* owner = *reinterpret_cast<u8**>(skin + 0xb0);
            if (owner[0x200] != 0u) {
                const std::int64_t slot = *reinterpret_cast<const std::int32_t*>(skin + 0x98);
                skin_mat = *reinterpret_cast<const float* const*>(skin + slot * 8 + 0x20);
            }
        }
        if (skin_mat != nullptr) {
            std::memcpy(out_inst_row + 0x00, skin_mat, 0x30u);
            if (out_bone_dst != nullptr) {
                *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x50) =
                    inst_idx * (*reinterpret_cast<const std::uint32_t*>(skin + 0xa0));
            } else {
                *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x50) = 0u;
            }
        } else {
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x00), _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f));
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x10), _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f));
            _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x20), _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f));
            *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x50) = inst_idx;
        }
        _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x40), vec430);
        if (u8* d30 = *reinterpret_cast<u8**>(draw_obj + 0x30)) {
            if (d30[0xd1] != 0u || d30[0xd0] != 0u) {
                _mm_storeu_ps(reinterpret_cast<float*>(out_inst_row + 0x30),
                              _mm_setr_ps(1.0f, 1.0f, 0.0f, 0.0f));
            } else {
                std::memcpy(out_inst_row + 0x30, d30 + 0xc0, 0x10u);
            }
        }
        std::memcpy(out_inst_row + 0x70, item_env + 0xe0, 0x10u);
        std::memcpy(out_inst_row + 0x80, item_env + 0x14c, 0x10u);

        const std::uint32_t st1c = *reinterpret_cast<const std::uint32_t*>(pass_state + 0x1c);
        if ((st1c - 0x0fu) <= 1u) {
            if (light_mgr[0x5940] != 0u) {
                const std::uint64_t k = *reinterpret_cast<const std::uint64_t*>(item_env + 0x100);
                const std::uint32_t lo = static_cast<std::uint32_t>(k);
                const std::uint32_t hi = static_cast<std::uint32_t>(k >> 32u);
                u8* tbl = *reinterpret_cast<u8**>(light_mgr + static_cast<std::size_t>(lo) * 8u + 0x58a0);
                *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x60) =
                    *reinterpret_cast<const std::uint32_t*>(tbl + static_cast<std::size_t>(hi) * 48u + 0x04);
            } else {
                u8* host = *reinterpret_cast<u8**>(light_mgr + 0x5880);
                u8* probe_map = *reinterpret_cast<u8**>(host + 0x978);
                const std::uint64_t pkey = *reinterpret_cast<const std::uint64_t*>(item_env + 0x108);
                u8* probe = static_cast<u8*>(EnvProbeMapLookupImpl(probe_map, pkey));
                *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x60) =
                    *reinterpret_cast<const std::uint32_t*>(probe + 0x08);
            }
        } else {
            *reinterpret_cast<std::uint32_t*>(out_inst_row + 0x60) = 0u;
        }
    }

    if (out_bone_dst != nullptr) {
        u8* skin = *reinterpret_cast<u8**>(item + 0x08);
        u8* owner = *reinterpret_cast<u8**>(skin + 0xb0);
        const void* src = nullptr;
        if (owner[0x200] != 0u) {
            const std::int64_t slot = *reinterpret_cast<const std::int32_t*>(skin + 0x98);
            src = *reinterpret_cast<const void* const*>(skin + slot * 8 + 0x20);
        }
        const std::size_t nbytes =
            static_cast<std::size_t>(*reinterpret_cast<const std::uint32_t*>(skin + 0xa0)) * 48u;
        if (nbytes > 0u && src != nullptr) {
            std::memcpy(out_bone_dst, src, nbytes);
        }
    }

    if (xray) [[unlikely]] {
        const std::uint64_t tot = __rdtsc() - t_start;
        if (cyc_upd > 0ULL) RecordCmd294Sample((0x05ULL << 56u) | 0x2253002ULL, cyc_upd);
        if (tot > cyc_upd) RecordCmd294Sample((0x05ULL << 56u) | 0x2253001ULL, tot - cyc_upd);
    }
}

// [26] 0x0f16a90 (950 B) — SfxDrawCtx_Init
void PS4_SYSV_ABI GameEngine_SfxDrawCtx_Init(u8* self, void* cmd_ctx, void* gnm_ctx,
                                             void* ctx_slot, void* r13_e8,
                                             void* sfx_renderer) noexcept {
    using BaseCtorFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
    ResolveFn<BaseCtorFn>(0x2b7f6e0ULL)(self, gnm_ctx, ctx_slot);

    *reinterpret_cast<std::uint64_t*>(self + 0x00) = ResolveVma(0x52eb790ULL) + 0x10ULL;
    *reinterpret_cast<void**>(self + 0xf8) = cmd_ctx;
    *reinterpret_cast<std::uint32_t*>(self + 0x8a0) = 0u;
    self[0x8f8] = 0u;
    std::memset(self + 0x100, 0, 0x28u);
    *reinterpret_cast<std::uint64_t*>(self + 0x8fc) = 0x461c40003f800000ULL;
    _mm_storeu_ps(reinterpret_cast<float*>(self + 0x910), _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f));
    *reinterpret_cast<std::uint32_t*>(self + 0x930) = 0u;
    *reinterpret_cast<std::uint32_t*>(self + 0x934) = 0xFFFFFFFFu;
    *reinterpret_cast<std::uint32_t*>(self + 0x938) = 0u;
    *reinterpret_cast<std::uint32_t*>(self + 0x93c) = 0xFFFFFFFFu;
    *reinterpret_cast<std::uint32_t*>(self + 0x940) = 0u;
    *reinterpret_cast<std::uint32_t*>(self + 0x944) = 0xFFFFFFFFu;
    self[0x948] = 0u;
    *reinterpret_cast<std::uint32_t*>(self + 0x968) = 1u;
    *reinterpret_cast<std::uint32_t*>(self + 0x96c) = 1u;
    *reinterpret_cast<void**>(self + 0x970) = sfx_renderer;
    std::memset(self + 0x978, 0, 0x20u);
    *reinterpret_cast<std::uint32_t*>(self + 0x9a0) = 8u;
    *reinterpret_cast<std::uint64_t*>(self + 0x9a8) = 0ULL;
    *reinterpret_cast<std::uint32_t*>(self + 0x9b0) = 0xFFFFFFFFu;
    *reinterpret_cast<void**>(self + 0x128) = r13_e8;

    if (sfx_renderer != nullptr) {
        // Single non-overlapping zero of [0x130 .. 0x8f8) (eliminates PS4's 3x overlapping zeroes).
        std::memset(self + 0x130, 0, 0x7c8u);
        const __m128 ones = _mm_set1_ps(1.0f);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x4f0), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x500), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x510), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x520), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x5c0), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x5e0), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x5f0), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x600), ones);
        _mm_storeu_ps(reinterpret_cast<float*>(self + 0x620), ones);
        *reinterpret_cast<std::uint64_t*>(self + 0x950) = ~0ULL;
        *reinterpret_cast<std::uint64_t*>(self + 0x958) = ~0ULL;
        *reinterpret_cast<std::uint64_t*>(self + 0x960) = ~0ULL;
        *reinterpret_cast<std::uint64_t*>(self + 0x998) = 0ULL;
        self[0x9a4] = 0u;
        self[0x9a5] = 0u;
        self[0x9b4] = 0u;
        self[0x9b5] = 0u;
        *reinterpret_cast<std::uint32_t*>(self + 0x434) = 0x38d1b717u;
        *reinterpret_cast<std::uint32_t*>(self + 0x438) = 0x7f7fffffu;
        *reinterpret_cast<std::uint32_t*>(self + 0x43c) = 0x38d1b717u;
        *reinterpret_cast<std::uint32_t*>(self + 0x2b4) = 0x38d1b717u;
        *reinterpret_cast<std::uint32_t*>(self + 0x2b8) = 0x7f7fffffu;
        *reinterpret_cast<std::uint32_t*>(self + 0x2bc) = 0x38d1b717u;
    } else {
        std::memset(self + 0x950, 0, 0x18u);
    }
}

// [27] 0x0f1cc90 (959 B) — SfxDraw_Dispatch
void PS4_SYSV_ABI GameEngine_SfxDraw_Dispatch(u8* pass_ctx, u8* sfx_renderer, u8* pkt) noexcept {
    if (*reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114) == 0x36u) {
        return;
    }
    u8* sfx_mgr = *reinterpret_cast<u8**>(pkt + 0x10);
    if (sfx_mgr == nullptr) {
        return;
    }

    using GetCtxTypeFn = std::uint32_t(PS4_SYSV_ABI*)(void*);
    const std::uint32_t ctx_type =
        ResolveFn<GetCtxTypeFn>(0x216a7c0ULL)(*reinterpret_cast<void**>(pass_ctx + 0x438));
    u8* cmd_ctx = *reinterpret_cast<u8**>(pass_ctx + 0x430);

    std::int32_t worker_idx = 0;
    std::uint8_t is_imm = 0u;
    void* ctx_slot = nullptr;
    if (ctx_type != 0u) {
        worker_idx = *reinterpret_cast<const std::int32_t*>(cmd_ctx + 0x2098);
        std::int64_t clamped = 0;
        if (worker_idx >= 0) {
            const std::int32_t max_w = *reinterpret_cast<const std::int32_t*>(sfx_mgr + 0xe0);
            clamped = (max_w > worker_idx) ? worker_idx : max_w;
        }
        auto** slots = *reinterpret_cast<void***>(sfx_mgr + 0xd8);
        ctx_slot = slots[clamped];
        is_imm = 0u;
    } else {
        ctx_slot = *reinterpret_cast<void**>(sfx_mgr + 0xd0);
        worker_idx = 0;
        is_imm = 1u;
    }

    u8* cam = *reinterpret_cast<u8**>(pass_ctx + 0x3f8);
    alignas(16) u8 cam_mat[0x40];
    std::memcpy(cam_mat, cam, 0x40u);

    alignas(16) u8 sfx_ctx[0xa00];
    GameEngine_SfxDrawCtx_Init(sfx_ctx, cmd_ctx, *reinterpret_cast<void**>(cmd_ctx + 0x08),
                               ctx_slot, *reinterpret_cast<void**>(sfx_mgr + 0xe8), sfx_renderer);

    *reinterpret_cast<void**>(sfx_ctx + 0x9a8) = sfx_mgr;
    sfx_ctx[0x9a5] = (*reinterpret_cast<const std::uint32_t*>(pkt + 0x50) == 2u) ? 1u : 0u;
    *reinterpret_cast<std::uint64_t*>(sfx_ctx + 0x968) = *reinterpret_cast<const std::uint64_t*>(pkt + 0x40);
    *reinterpret_cast<void**>(sfx_ctx + 0x998) = *reinterpret_cast<void**>(pass_ctx + 0x3f8);
    sfx_ctx[0x9b5] = sfx_mgr[0x5cc];
    *reinterpret_cast<std::uint64_t*>(sfx_ctx + 0x100) = *reinterpret_cast<const std::uint64_t*>(sfx_mgr + 0xf0);
    *reinterpret_cast<std::uint64_t*>(sfx_ctx + 0x108) = *reinterpret_cast<const std::uint64_t*>(sfx_mgr + 0xf8);
    *reinterpret_cast<std::uint64_t*>(sfx_ctx + 0x110) = *reinterpret_cast<const std::uint64_t*>(sfx_mgr + 0x100);
    *reinterpret_cast<std::uint64_t*>(sfx_ctx + 0x120) = *reinterpret_cast<const std::uint64_t*>(sfx_mgr + 0x110);
    *reinterpret_cast<std::uint64_t*>(sfx_ctx + 0x118) = *reinterpret_cast<const std::uint64_t*>(sfx_mgr + 0x108);

    using SetPassFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t);
    using SetMatsFn = void(PS4_SYSV_ABI*)(void*, const void*, const void*, const void*);
    using SetProjFn = void(PS4_SYSV_ABI*)(void*, const void*);
    ResolveFn<SetPassFn>(0x0f16e80ULL)(sfx_ctx, *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x118),
                                       *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114));
    ResolveFn<SetMatsFn>(0x0f16ee0ULL)(sfx_ctx, cam_mat, pass_ctx + 0x10, pass_ctx + 0x50);
    ResolveFn<SetProjFn>(0x0f17070ULL)(sfx_ctx, pass_ctx + 0x90);

    cam = *reinterpret_cast<u8**>(pass_ctx + 0x3f8);
    *reinterpret_cast<float*>(sfx_ctx + 0x8fc) = *reinterpret_cast<const float*>(cam + 0x54);
    *reinterpret_cast<float*>(sfx_ctx + 0x900) = *reinterpret_cast<const float*>(cam + 0x58);
    std::memcpy(sfx_ctx + 0x910, cam + 0x30, 0x10u);

    using GetInfoFn = u8*(PS4_SYSV_ABI*)(void*);
    {
        auto* rvt = *reinterpret_cast<void** const*>(sfx_renderer);
        u8* info = reinterpret_cast<GetInfoFn>(rvt[0x50 / 8])(sfx_renderer);
        const float x = *reinterpret_cast<const float*>(info + 0x2c);
        const float y = *reinterpret_cast<const float*>(info + 0x3c);
        const float z = *reinterpret_cast<const float*>(info + 0x4c);
        _mm_storeu_ps(reinterpret_cast<float*>(sfx_ctx + 0x920), _mm_setr_ps(x, y, z, 0.0f));
    }

    if (u8* p20 = *reinterpret_cast<u8**>(pkt + 0x20)) {
        if (void* p48 = *reinterpret_cast<void**>(p20 + 0x48)) {
            *reinterpret_cast<void**>(sfx_ctx + 0x980) = p48;
            *reinterpret_cast<void**>(sfx_ctx + 0x8d0) = p48;
        }
    }
    u8* p28 = *reinterpret_cast<u8**>(pkt + 0x28);
    if (p28 != nullptr) {
        if (void* p48 = *reinterpret_cast<void**>(p28 + 0x48)) {
            *reinterpret_cast<void**>(sfx_ctx + 0x978) = p48;
        }
    }
    if (void* p48 = *reinterpret_cast<void**>(pkt + 0x48)) {
        *reinterpret_cast<void**>(sfx_ctx + 0x8f0) = p48;
    }
    *reinterpret_cast<void**>(sfx_ctx + 0x8d8) = p28;
    *reinterpret_cast<void**>(sfx_ctx + 0x8e0) = *reinterpret_cast<void**>(pkt + 0x30);
    *reinterpret_cast<void**>(sfx_ctx + 0x8e8) = *reinterpret_cast<void**>(pkt + 0x38);

    void* draw_item = *reinterpret_cast<void**>(pkt + 0x00);
    const std::int32_t kind_id = *reinterpret_cast<const std::int32_t*>(pkt + 0x08);
    {
        auto* rvt = *reinterpret_cast<void** const*>(sfx_renderer);
        u8* info = reinterpret_cast<GetInfoFn>(rvt[0x50 / 8])(sfx_renderer);
        u8* p58 = *reinterpret_cast<u8**>(info + 0x58);
        if (u8* p40 = *reinterpret_cast<u8**>(p58 + 0x40)) {
            std::memcpy(sfx_ctx + 0x950, p40 + 0x18, 0x18u);
            *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x9b0) =
                *reinterpret_cast<const std::uint32_t*>(p40 + 0x30);
        }
    }

    *reinterpret_cast<void**>(pkt + 0x58) = *reinterpret_cast<void**>(pkt + 0x10);
    *reinterpret_cast<void**>(pkt + 0x60) = pass_ctx;
    const std::uint32_t pkt_0c = *reinterpret_cast<const std::uint32_t*>(pkt + 0x0c);
    *reinterpret_cast<std::uint32_t*>(pkt + 0x68) = pkt_0c;
    *reinterpret_cast<std::int32_t*>(pkt + 0x6c) = worker_idx;
    pkt[0x70] = is_imm;
    *reinterpret_cast<void**>(sfx_ctx + 0x10) = pkt + 0x58;

    std::uint32_t pass_kind = 0u;
    if (kind_id == 0x1e) {
        pass_kind = 0u;
    } else if (kind_id == 0x1f) {
        pass_kind = 1u;
        *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x18) = 1u;
        *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x1c) = pkt_0c;
    } else if (kind_id == 0x28) {
        pass_kind = 5u;
        *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x18) = 5u;
        *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x1c) = 1u;
    } else {
        pass_kind = 3u;
        *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x18) = 3u;
        *reinterpret_cast<std::uint32_t*>(sfx_ctx + 0x1c) = pkt_0c;
    }

    *reinterpret_cast<std::uint32_t*>(sfx_renderer + 0x08) = pass_kind;
    auto* rvt = *reinterpret_cast<void** const*>(sfx_renderer);
    void* draw_fn = rvt[0x10 / 8];
    using SfxRenderFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*);
    const bool opt = NativeOptActive();
    const bool xray = Cmd294XRayEnabled();
    const std::uintptr_t fn_addr = reinterpret_cast<std::uintptr_t>(draw_fn);
    const std::uint64_t ts0 = xray ? __rdtsc() : 0ULL;
    if (opt && fn_addr == ResolveVma(0x28ba4b0ULL)) {
        GameEngine_SfxRenderer_Draw(sfx_renderer, sfx_ctx, static_cast<u8*>(draw_item),
                                    *reinterpret_cast<void**>(sfx_ctx + 0x10));
    } else if (opt && fn_addr == ResolveVma(0x28baa40ULL)) {
        GameEngine_SfxRendererB_Draw(sfx_renderer, sfx_ctx, static_cast<u8*>(draw_item));
    } else {
        reinterpret_cast<SfxRenderFn>(draw_fn)(sfx_renderer, sfx_ctx, draw_item,
                                               *reinterpret_cast<void**>(sfx_ctx + 0x10));
    }
    if (xray) [[unlikely]] {
        const std::uint64_t ts1 = __rdtsc();
        if (ts1 >= ts0) {
            RecordCmd294SampleRaw(MakeCmd294Tag(0xF0ULL, draw_fn), ts1 - ts0, 1ULL);
        }
    }

    using SfxCtxDtorFn = void(PS4_SYSV_ABI*)(void*);
    ResolveFn<SfxCtxDtorFn>(0x0f16e70ULL)(sfx_ctx);
}

// ============================================================================
// Batch 8 — InstancedDraw_EmitSingle (`0x225c7a0`), GXCmdQueue_PreparePassState
//           (`0x22d1600`), and 4 Tile-Light Bucket Templates (`0x22bc720`,
//           `0x22bd110`, `0x22bdb00`, `0x22be4f0` — 10,816 B ASM total)
// ============================================================================

// [28] 0x225c7a0 (179 B) — InstancedDraw_EmitSingle
void PS4_SYSV_ABI GameEngine_InstancedDraw_EmitSingle(u8* render_ctx, u8* pkt) noexcept {
    alignas(32) u8 local_pkt[0x70];
    std::memcpy(local_pkt, pkt, 0x60u);
    *reinterpret_cast<std::uint32_t*>(local_pkt + 0x60) = 1u;
    *reinterpret_cast<std::uint32_t*>(local_pkt + 0x64) = 0u;
    void* single_ptr = *reinterpret_cast<void**>(pkt + 0x68);
    *reinterpret_cast<void**>(local_pkt + 0x68) = single_ptr;
    GameEngine_InstancedDraw_SortAndEmit(render_ctx, local_pkt,
                                         reinterpret_cast<void**>(local_pkt + 0x68));
}

// [29] 0x22d1600 (497 B) — GXCmdQueue_PreparePassState
void PS4_SYSV_ABI GameEngine_GXCmdQueue_PreparePassState(u8* self, u8* render_ctx, u8* state_cache,
                                                         std::uint32_t sort_key,
                                                         std::uint8_t skip_flag) noexcept {
    if (skip_flag != 0u) {
        return;
    }
    const std::uint32_t key_hi = sort_key & 0xFFFF0000u;
    if (*reinterpret_cast<const std::uint32_t*>(state_cache) == key_hi) {
        return;
    }

    // Dinkumware RB-tree floor lookup: find entry with largest key <= key_hi (0x22d164d..0x22d16eb).
    u8* map_owner = *reinterpret_cast<u8**>(self + 0x20);
    const u8* const head = *reinterpret_cast<const u8* const*>(map_owner + 0x138);
    const u8* lb = head;
    const u8* node = *reinterpret_cast<const u8* const*>(head + 0x08);
    while (node[0x19] == 0u) {
        if (*reinterpret_cast<const std::uint32_t*>(node + 0x20) < key_hi) {
            node = *reinterpret_cast<const u8* const*>(node + 0x10);
        } else {
            lb = node;
            node = *reinterpret_cast<const u8* const*>(node + 0x00);
        }
    }

    const u8* chosen = lb;
    if (lb == head || *reinterpret_cast<const std::uint32_t*>(lb + 0x20) != key_hi) {
        // Step back one in-order predecessor; return if already at begin() (`head->left`).
        if (lb == *reinterpret_cast<const u8* const*>(head + 0x00)) {
            return;
        }
        if (lb[0x19] != 0u) {
            chosen = *reinterpret_cast<const u8* const*>(lb + 0x10); // head->right = rightmost
        } else {
            const u8* left = *reinterpret_cast<const u8* const*>(lb + 0x00);
            if (left[0x19] == 0u) {
                const u8* cur = left;
                const u8* r = *reinterpret_cast<const u8* const*>(cur + 0x10);
                while (r[0x19] == 0u) {
                    cur = r;
                    r = *reinterpret_cast<const u8* const*>(cur + 0x10);
                }
                chosen = cur;
            } else {
                const u8* cur = lb;
                const u8* par = *reinterpret_cast<const u8* const*>(cur + 0x08);
                while (par[0x19] == 0u && cur == *reinterpret_cast<const u8* const*>(par + 0x00)) {
                    cur = par;
                    par = *reinterpret_cast<const u8* const*>(cur + 0x08);
                }
                if (cur[0x19] == 0u) {
                    chosen = par;
                } else {
                    chosen = cur;
                }
            }
        }
    }

    void* pass_obj = *reinterpret_cast<void* const*>(chosen + 0x28);
    if (pass_obj == nullptr) {
        return;
    }

    if (*reinterpret_cast<void**>(state_cache + 0x10) != pass_obj) {
        const bool xray =
            Cmd294XRayEnabled() &&
            ((((key_hi >> 16u) ^ g_cmd294_seed.load(std::memory_order_relaxed)) & 7u) == 0u);
        u8* cmd_ctx = *reinterpret_cast<u8**>(render_ctx + 0x430);
        if (cmd_ctx[0x2093] != 0u) {
            const std::uint64_t tr0 = xray ? __rdtsc() : 0ULL;
            u8* gnm = *reinterpret_cast<u8**>(render_ctx + 0x438);
            alignas(32) u8 zeros[0x48]{};
            using DecompFn = void(PS4_SYSV_ABI*)(void*, void*, const void*);
            using Flush2Fn = void(PS4_SYSV_ABI*)(void*, void*);
            using Reset1Fn = void(PS4_SYSV_ABI*)(void*);
            ResolveFn<DecompFn>(0x26d3070ULL)(gnm + 0xb558, gnm, zeros);
            ResolveFn<Flush2Fn>(0x26b9850ULL)(gnm + 0xb478, gnm + 0x10);
            ResolveFn<Flush2Fn>(0x26cd190ULL)(gnm + 0x50, gnm);
            ResolveFn<Reset1Fn>(0x26af700ULL)(gnm + 0x10);
            ResolveFn<Reset1Fn>(0x26bba10ULL)(gnm + 0xb518);
            ResolveFn<Reset1Fn>(0x26d3300ULL)(gnm + 0xb528);
            ResolveFn<Reset1Fn>(0x26d2d20ULL)(gnm + 0xb558);
            std::memset(gnm + 0xb730, 0, 0x23a8u);
            if (xray) [[unlikely]] {
                const std::uint64_t tr1 = __rdtsc();
                if (tr1 >= tr0) RecordCmd294Sample((0x05ULL << 56u) | 0x22d1001ULL, tr1 - tr0);
            }
        }
        const std::uint64_t ta0 = xray ? __rdtsc() : 0ULL;
        using ApplyPassFn = void(PS4_SYSV_ABI*)(void*, void*);
        auto* rvt = *reinterpret_cast<void** const*>(render_ctx);
        void* apply_fn = rvt[0x10 / 8];
        if (NativeOptActive() &&
            reinterpret_cast<std::uintptr_t>(apply_fn) == ResolveVma(0x22d32d0ULL)) {
            GameEngine_RenderPassCtx_ApplyPassState(render_ctx, static_cast<const u8*>(pass_obj));
        } else {
            reinterpret_cast<ApplyPassFn>(apply_fn)(render_ctx, pass_obj);
        }
        if (xray) [[unlikely]] {
            const std::uint64_t ta1 = __rdtsc();
            if (ta1 >= ta0) RecordCmd294Sample(MakeCmd294Tag(0xF2ULL, apply_fn), ta1 - ta0);
        }
        *reinterpret_cast<void**>(state_cache + 0x10) = pass_obj;
    }
    *reinterpret_cast<std::uint32_t*>(state_cache) = key_hi;
}

} // extern "C"

namespace {

template <std::uint32_t kBatchCap, std::size_t kDepthOff, std::uintptr_t kPackCtxVtblVma>
[[gnu::always_inline]] inline void TileLightDrawBucketImpl(u8* light_mgr, u8* pass_ctx,
                                                           const DlPtrVec* light_vec,
                                                           void** ps_table) noexcept {
    void** cur = light_vec->begin;
    void** const end = light_vec->end;
    if (cur == end) {
        return;
    }

    const bool opt = NativeOptActive();
    u8* const orig_cmd_ctx = *reinterpret_cast<u8**>(pass_ctx + 0x430);
    u8* const env_6078 = *reinterpret_cast<u8**>(light_mgr + 0x6078);
    void** const ds_65d0_ptr = reinterpret_cast<void**>(light_mgr + 0x65d0);

    using PackLightVtFn = void(PS4_SYSV_ABI*)(void*, void*);
    using UpdateSubFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                            const void*, std::uint32_t, std::uint32_t);
    using DrawQuadFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
    const auto fn_update = ResolveFn<UpdateSubFn>(0x2168a20ULL);
    const auto fn_draw = ResolveFn<DrawQuadFn>(0x21696c0ULL);

    const float* const proj_r2 = reinterpret_cast<const float*>(pass_ctx + 0x70);
    const float* const proj_r3 = reinterpret_cast<const float*>(pass_ctx + 0x80);
    auto project_ndc_z = [&](float z) noexcept -> float {
        const float nz = z * proj_r2[2] + proj_r3[2];
        const float nw = z * proj_r2[3] + proj_r3[3];
        if (nz > 0.0f && nw > 0.0f) {
            const float q = nz / nw;
            return (q < 1.0f) ? q : 1.0f;
        }
        return 0.0f;
    };

    auto draw_tile_quad = [&](u8* draw_ctx) noexcept {
        void* vb = *reinterpret_cast<void**>(env_6078 + 0x9a0);
        *reinterpret_cast<void**>(draw_ctx + 0x280) = vb;
        *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x380) = 0x18u;
        *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x400) = 0u;
        u8* dgnm = *reinterpret_cast<u8**>(draw_ctx + 0x08);
        *reinterpret_cast<std::uint32_t*>(dgnm + 0x25f0) |= 1u;
        *reinterpret_cast<void**>(dgnm + 0xb750) = vb;
        *reinterpret_cast<std::uint32_t*>(dgnm + 0xb850) = 0x18u;
        *reinterpret_cast<std::uint32_t*>(dgnm + 0xb8d0) = 0u;
        *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x268) = 5u;
        *reinterpret_cast<std::uint32_t*>(dgnm + 0xb738) = 5u;
        std::memset(draw_ctx + 0x1670, 0, 0xb8u);
        *reinterpret_cast<std::uint64_t*>(draw_ctx + 0x1680) = 0x0eULL;
        *reinterpret_cast<std::uint64_t*>(draw_ctx + 0x1688) = 0x08ULL;
        fn_draw(dgnm, dgnm + 0xb730, 4u, 0u);
    };

    alignas(32) u8 cb1_buf[0x6c0];
    alignas(32) u8 cb2_buf[0xc0];
    void* batch[kBatchCap];

    struct LightPackCtx {
        std::uint64_t vtbl;        // +0x00
        u8* cmd_ctx;               // +0x08
        void** cb1_holder;         // +0x10
        u8* cb1_buf;               // +0x18
        void** cb2_holder;         // +0x20
        u8* cb2_buf;               // +0x28
        std::uint32_t f30;         // +0x30
        std::uint32_t f34;         // +0x34
        std::uint32_t f38;         // +0x38
        std::uint32_t pad3c;       // +0x3c
    };

    while (cur != end) {
        u8* first = static_cast<u8*>(*cur++);
        batch[0] = first;
        float min_z = *reinterpret_cast<const float*>(first + kDepthOff);
        float max_z = *reinterpret_cast<const float*>(first + kDepthOff + 4u);
        std::uint32_t cnt = 1u;
        while (cur != end && cnt < kBatchCap) {
            u8* l = static_cast<u8*>(*cur++);
            const float z0 = *reinterpret_cast<const float*>(l + kDepthOff);
            const float z1 = *reinterpret_cast<const float*>(l + kDepthOff + 4u);
            if (z0 < min_z) min_z = z0;
            if (z1 > max_z) max_z = z1;
            batch[cnt++] = l;
        }

        const std::size_t bidx = static_cast<std::size_t>(cnt - 1u);
        void** cb1_holder = *reinterpret_cast<void***>(light_mgr + bidx * 8u + 0x6618);
        void** cb2_holder = *reinterpret_cast<void***>(light_mgr + bidx * 8u + 0x6688);

        if (opt) {
            // Mode 2: zero only the bytes read by the cnt-light CB (up to 12x less memset on 1-light tiles).
            std::size_t z1 = 0x6c0u;
            if (cb1_holder != nullptr && *cb1_holder != nullptr) {
                const std::size_t csz =
                    *reinterpret_cast<const std::uint32_t*>(static_cast<const u8*>(*cb1_holder) + 0x2c);
                const std::size_t need = std::max<std::size_t>(csz, static_cast<std::size_t>(cnt) * 0x90u);
                if (need < z1) z1 = need;
            }
            std::size_t z2 = 0xc0u;
            if (cb2_holder != nullptr && *cb2_holder != nullptr) {
                const std::size_t csz =
                    *reinterpret_cast<const std::uint32_t*>(static_cast<const u8*>(*cb2_holder) + 0x2c);
                const std::size_t need = std::max<std::size_t>(csz, static_cast<std::size_t>(cnt) * 0x10u);
                if (need < z2) z2 = need;
            }
            std::memset(cb1_buf, 0, z1);
            std::memset(cb2_buf, 0, z2);
        } else {
            std::memset(cb1_buf, 0, 0x6c0u);
            std::memset(cb2_buf, 0, 0xc0u);
        }

        LightPackCtx pctx{};
        pctx.vtbl = ResolveVma(kPackCtxVtblVma);
        pctx.cmd_ctx = orig_cmd_ctx;
        pctx.cb1_holder = cb1_holder;
        pctx.cb1_buf = cb1_buf;
        pctx.cb2_holder = cb2_holder;
        pctx.cb2_buf = cb2_buf;
        pctx.f30 = 0u;
        pctx.f34 = 7u;
        pctx.f38 = 0u;

        for (std::uint32_t i = 0u; i < cnt; ++i) {
            void* l = batch[i];
            auto* lvt = *reinterpret_cast<void** const*>(l);
            reinterpret_cast<PackLightVtFn>(lvt[0x10 / 8])(l, &pctx);
        }

        // Upload & bind PS CB slot 1 (`cb1`).
        {
            u8* cc = pctx.cmd_ctx;
            void** h1 = pctx.cb1_holder;
            if (pctx.cb1_buf != nullptr && *h1 != nullptr) {
                u8* g = *reinterpret_cast<u8**>(cc + 0x08);
                fn_update(g, g + 0xb730, *h1, 0u, 0u, pctx.cb1_buf, 0u, 0u);
                cc = pctx.cmd_ctx;
                h1 = pctx.cb1_holder;
            }
            void* cb1_res = *h1;
            *reinterpret_cast<void**>(cc + 0x970) = cb1_res;
            std::uint32_t& min_c = *reinterpret_cast<std::uint32_t*>(cc + 0x9d8);
            if (min_c != 0u) min_c = 1u;
            std::uint32_t& max_c = *reinterpret_cast<std::uint32_t*>(cc + 0x9dc);
            if (max_c <= 2u) max_c = 2u;
            u8* g = *reinterpret_cast<u8**>(cc + 0x08);
            *reinterpret_cast<std::uint64_t*>(g + 0x1978) |= 0x20000ULL;
            MarkGnmResourceUsage(static_cast<u8*>(cb1_res), 0x100002ULL);
            *reinterpret_cast<void**>(g + 0xd530) = cb1_res;
        }

        // Upload & bind PS CB slot 2 (`cb2`).
        {
            u8* cc = pctx.cmd_ctx;
            if (pctx.cb2_buf != nullptr) {
                void* r2 = *pctx.cb2_holder;
                if (r2 != nullptr) {
                    u8* g = *reinterpret_cast<u8**>(cc + 0x08);
                    fn_update(g, g + 0xb730, r2, 0u, 0u, pctx.cb2_buf, 0u, 0u);
                    cc = pctx.cmd_ctx;
                }
            }
            void* cb2_res = *pctx.cb2_holder;
            *reinterpret_cast<void**>(cc + 0x978) = cb2_res;
            std::uint32_t& min_c = *reinterpret_cast<std::uint32_t*>(cc + 0x9d8);
            if (min_c >= 2u) min_c = 2u;
            std::uint32_t& max_c = *reinterpret_cast<std::uint32_t*>(cc + 0x9dc);
            if (max_c <= 3u) max_c = 3u;
            u8* g = *reinterpret_cast<u8**>(cc + 0x08);
            *reinterpret_cast<std::uint64_t*>(g + 0x1978) |= 0x40000ULL;
            MarkGnmResourceUsage(static_cast<u8*>(cb2_res), 0x100004ULL);
            *reinterpret_cast<void**>(g + 0xd538) = cb2_res;
        }

        // Bind InputLayout + VS on orig_cmd_ctx.
        {
            u8* og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            void* il = *reinterpret_cast<void**>(light_mgr + 0x60a8);
            void* vs = *reinterpret_cast<void**>(light_mgr + 0x60a0);
            *reinterpret_cast<void**>(orig_cmd_ctx + 0x260) = il;
            *reinterpret_cast<void**>(og + 0xb730) = il;
            *reinterpret_cast<void**>(orig_cmd_ctx + 0x780) = vs;
            *reinterpret_cast<void**>(og + 0xc1b8) = vs;
        }

        const float ndc_min = project_ndc_z(min_z);
        const float ndc_max = project_ndc_z(max_z);

        auto bind_vs_z_cb = [&](float z_val) noexcept {
            alignas(16) float z_cb[4] = {z_val, 0.0f, 0.0f, 0.0f};
            void** h = *reinterpret_cast<void***>(light_mgr + 0x6680);
            void* z_res = *h;
            u8* og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            if (z_res != nullptr) {
                fn_update(og, og + 0xb730, z_res, 0u, 0u, z_cb, 0u, 0u);
                z_res = **reinterpret_cast<void***>(light_mgr + 0x6680);
                og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            }
            *reinterpret_cast<void**>(orig_cmd_ctx + 0x6a0) = z_res;
            std::uint32_t& min_c = *reinterpret_cast<std::uint32_t*>(orig_cmd_ctx + 0x6f0);
            if (min_c >= 4u) min_c = 4u;
            std::uint32_t& max_c = *reinterpret_cast<std::uint32_t*>(orig_cmd_ctx + 0x6f4);
            if (max_c <= 5u) max_c = 5u;
            *reinterpret_cast<std::uint64_t*>(og + 0x78) |= 0x100000ULL;
            MarkGnmResourceUsage(static_cast<u8*>(z_res), 0x10010ULL);
            *reinterpret_cast<void**>(og + 0xc168) = z_res;
        };

        if (light_mgr[0x6098] == 0u) {
            // Fast 1-pass Hardware Depth Bounds Test path.
            void* ds = nullptr;
            if (*GuestPtr<u8>(0x513ae88ULL) != 0u) {
                ds = *ds_65d0_ptr;
            } else {
                u8* gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
                u8* ds_tbl = *reinterpret_cast<u8**>(gx_dev + 0x250);
                ds = *reinterpret_cast<void**>(ds_tbl + 0x1d8);
            }
            *reinterpret_cast<void**>(orig_cmd_ctx + 0x210) = ds;
            orig_cmd_ctx[0x218] = 0xFFu;
            u8* og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            *reinterpret_cast<void**>(og + 0xbc08) = ds;
            og[0xbcb4] = 0xFFu;
            *reinterpret_cast<float*>(og + 0xbca8) = ndc_min;
            *reinterpret_cast<float*>(og + 0xbcac) = ndc_max;
        } else {
            // 2-pass stencil depth-bounds fallback.
            u8* og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            *reinterpret_cast<void**>(orig_cmd_ctx + 0xa68) = nullptr;
            *reinterpret_cast<void**>(og + 0xd598) = nullptr;
            void* ds0 = *reinterpret_cast<void**>(light_mgr + 0x65c0);
            *reinterpret_cast<void**>(orig_cmd_ctx + 0x210) = ds0;
            orig_cmd_ctx[0x218] = 1u;
            *reinterpret_cast<void**>(og + 0xbc08) = ds0;
            og[0xbcb4] = 1u;
            bind_vs_z_cb(ndc_max);
            draw_tile_quad(*reinterpret_cast<u8**>(pass_ctx + 0x440));
            void* ds1 = *reinterpret_cast<void**>(light_mgr + 0x65c8);
            *reinterpret_cast<void**>(orig_cmd_ctx + 0x210) = ds1;
            orig_cmd_ctx[0x218] = 1u;
            og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            *reinterpret_cast<void**>(og + 0xbc08) = ds1;
            og[0xbcb4] = 1u;
        }

        // Bind count-matched lighting PS, upload z_min VS CB, and draw lit tile quad.
        {
            void* ps = ps_table[bidx];
            u8* og = *reinterpret_cast<u8**>(orig_cmd_ctx + 0x08);
            *reinterpret_cast<void**>(orig_cmd_ctx + 0xa68) = ps;
            *reinterpret_cast<void**>(og + 0xd598) = ps;
            bind_vs_z_cb(ndc_min);
            draw_tile_quad(*reinterpret_cast<u8**>(pass_ctx + 0x440));
        }
    }
}

} // namespace

extern "C" {

// [30] 0x22bc720 (2,535 B) — TileLight_DrawBucketA (Point/Area, batch=12, z_off=0x08, vtbl=0x53610a0)
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketA(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept {
    TileLightDrawBucketImpl<12u, 0x08u, 0x53610a0ULL>(
        light_mgr, pass_ctx, static_cast<const DlPtrVec*>(light_vec), ps_table);
}

// [31] 0x22bd110 (2,535 B) — TileLight_DrawBucketB (Spot, batch=4, z_off=0x08, vtbl=0x53610d0)
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketB(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept {
    TileLightDrawBucketImpl<4u, 0x08u, 0x53610d0ULL>(
        light_mgr, pass_ctx, static_cast<const DlPtrVec*>(light_vec), ps_table);
}

// [32] 0x22bdb00 (2,535 B) — TileLight_DrawBucketC (Shadowed Point, batch=4, z_off=0x18, vtbl=0x5361040)
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketC(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept {
    TileLightDrawBucketImpl<4u, 0x18u, 0x5361040ULL>(
        light_mgr, pass_ctx, static_cast<const DlPtrVec*>(light_vec), ps_table);
}

// [33] 0x22be4f0 (2,535 B) — TileLight_DrawBucketD (Shadowed Spot, batch=4, z_off=0x08, vtbl=0x5361070)
void PS4_SYSV_ABI GameEngine_TileLight_DrawBucketD(u8* light_mgr, u8* pass_ctx, void* light_vec,
                                                   void** ps_table) noexcept {
    TileLightDrawBucketImpl<4u, 0x08u, 0x5361070ULL>(
        light_mgr, pass_ctx, static_cast<const DlPtrVec*>(light_vec), ps_table);
}

// ============================================================================
// Batch 9 — SFX Renderer Dispatch (`0x28ba4b0`) & Param Eval Draw (`0x28bc5f0`)
// ============================================================================

// [35] 0x28bc5f0 (316 B) — SfxRenderer_DrawEvalParams
void PS4_SYSV_ABI GameEngine_SfxRenderer_DrawEvalParams(u8* sub_obj, u8* sfx_ctx) noexcept {
    void* draw_target = *reinterpret_cast<void**>(sub_obj + 0x28);
    if (draw_target == nullptr) {
        return;
    }

    const bool opt = NativeOptActive();
    const bool xray =
        Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(sub_obj) >> 4u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    // Inline TLS DLScratchAlloc mark (0x207d5b0) so we avoid 2 guest TLS calls while
    // preserving exact rewind semantics if draw_target->vtbl[+0x20] also touches scratch.
    using ScratchMarkFn = void*(PS4_SYSV_ABI*)();
    using ScratchAllocFn = void*(PS4_SYSV_ABI*)(void*, std::size_t);
    using ScratchRewindFn = void(PS4_SYSV_ABI*)(void*);

    u8* scratch_tls = opt ? *GuestTlsSlot<u8*>(0x53e4568ULL) : nullptr;
    void* scratch_mark = nullptr;
    if (scratch_tls != nullptr) {
        scratch_mark = *reinterpret_cast<void**>(scratch_tls + 0x10);
    } else {
        scratch_mark = ResolveFn<ScratchMarkFn>(0x207d5b0ULL)();
    }

    u8* param_desc = *reinterpret_cast<u8**>(sub_obj + 0x38);
    const std::uint32_t param_cnt = *reinterpret_cast<const std::uint32_t*>(param_desc + 0x08);
    alignas(16) std::uint32_t stack_params[256];
    void* param_buf = nullptr;

    if (param_cnt != 0u) {
        u8* p30 = *reinterpret_cast<u8**>(sub_obj + 0x30);
        u8* p58 = *reinterpret_cast<u8**>(p30 + 0x58);
        u8* curve_src = *reinterpret_cast<u8**>(p58 + 0x48);
        void* p48 = nullptr;
        void* p50 = nullptr;
        std::uint32_t c_cnt = 0u;
        if (curve_src != nullptr) {
            // Inlined 0x2851f40 / 0x2851f50 / 0x2851f30 getters.
            p48 = *reinterpret_cast<void**>(curve_src + 0x08);
            p50 = *reinterpret_cast<void**>(curve_src + 0x10);
            c_cnt = *reinterpret_cast<const std::uint32_t*>(curve_src + 0x18);
        }

        if (opt && param_cnt <= 256u) {
            param_buf = stack_params;
        } else {
            struct ScratchGuard {
                std::uint64_t vtbl;
                void* mark;
            } guard{ResolveVma(0x52b49e0ULL) + 0x10ULL, scratch_mark};
            param_buf = ResolveFn<ScratchAllocFn>(0x207d4b0ULL)(
                &guard, static_cast<std::size_t>(param_cnt) * 4u);
        }

        using EvalParamsFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, void*, void*,
                                                 std::uint32_t);
        const std::uint64_t te0 = xray ? __rdtsc() : 0ULL;
        ResolveFn<EvalParamsFn>(0x28799a0ULL)(
            param_buf, *reinterpret_cast<void**>(param_desc + 0x10),
            *reinterpret_cast<void**>(param_desc + 0x18), param_cnt, p48, p50, c_cnt);
        if (xray) [[unlikely]] {
            const std::uint64_t te1 = __rdtsc();
            if (te1 >= te0) RecordCmd294Sample((0x05ULL << 56u) | 0x28799a0ULL, te1 - te0);
        }
    }

    auto* dvt = *reinterpret_cast<void** const*>(draw_target);
    void* inner_draw_fn = dvt[0x20 / 8];
    using InnerDrawFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*);
    const std::uint64_t td0 = xray ? __rdtsc() : 0ULL;
    if (opt && reinterpret_cast<std::uintptr_t>(inner_draw_fn) == ResolveVma(0x28ec760ULL)) {
        GameEngine_SfxParticleMesh_Draw(static_cast<u8*>(draw_target), sfx_ctx, sub_obj + 0x30,
                                        param_buf);
    } else {
        reinterpret_cast<InnerDrawFn>(inner_draw_fn)(draw_target, sfx_ctx, sub_obj + 0x30,
                                                     param_buf);
    }
    if (xray) [[unlikely]] {
        const std::uint64_t td1 = __rdtsc();
        if (td1 >= td0) RecordCmd294Sample(MakeCmd294Tag(0xF0ULL, inner_draw_fn), td1 - td0);
    }

    if (scratch_tls != nullptr) {
        if (*reinterpret_cast<void**>(scratch_tls + 0x10) > scratch_mark) {
            *reinterpret_cast<void**>(scratch_tls + 0x10) = scratch_mark;
        }
    } else {
        ResolveFn<ScratchRewindFn>(0x207d5f0ULL)(scratch_mark);
    }
}

// [34] 0x28ba4b0 (228 B) — SfxRenderer_Draw
void PS4_SYSV_ABI GameEngine_SfxRenderer_Draw(u8* self, u8* sfx_ctx, u8* draw_item,
                                              void* /*user_data*/) noexcept {
    u8* sub_obj = *reinterpret_cast<u8**>(self + 0x10);
    if (sub_obj == nullptr) {
        return;
    }
    if (*reinterpret_cast<const std::uint32_t*>(sfx_ctx + 0x18) !=
        *reinterpret_cast<const std::uint32_t*>(self + 0x18)) {
        *reinterpret_cast<void**>(sfx_ctx + 0x08) = self;
        GameEngine_SfxRenderer_DrawEvalParams(sub_obj, sfx_ctx);
        return;
    }
    if (draw_item == nullptr) {
        return;
    }
    const std::uint32_t mode = *reinterpret_cast<const std::uint32_t*>(draw_item + 0x00);
    u8* payload = draw_item + 0x10;
    if (mode == 4u) {
        void* p0 = *reinterpret_cast<void**>(payload);
        if (p0 == nullptr) return;
        void* p1 = *reinterpret_cast<void**>(draw_item + 0x18);
        if (p1 == nullptr) return;
        void* p2 = *reinterpret_cast<void**>(draw_item + 0x20);
        if (p2 == nullptr) return;
        void* p3 = *reinterpret_cast<void**>(draw_item + 0x28);
        if (p3 == nullptr) return;
        float f30 = *reinterpret_cast<const float*>(draw_item + 0x30);
        const std::uint32_t flag38 = draw_item[0x38];
        using SfxMode4Fn = std::uint8_t(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, float*,
                                                       std::uint32_t);
        if (ResolveFn<SfxMode4Fn>(0x28bb200ULL)(sub_obj, p0, p1, p2, p3, &f30, flag38) != 0u) {
            *reinterpret_cast<std::uint32_t*>(self + 0x08) =
                *reinterpret_cast<const std::uint32_t*>(draw_item + 0x34);
        }
    } else if (mode == 2u) {
        using SfxMode2Fn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<SfxMode2Fn>(0x28bc730ULL)(sub_obj, payload);
    } else if (mode == 0u) {
        using SfxMode0Fn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<SfxMode0Fn>(0x28bb9c0ULL)(sub_obj, payload);
    } else {
        using SfxFallbackFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, void*);
        auto* svt = *reinterpret_cast<void** const*>(self);
        reinterpret_cast<SfxFallbackFn>(svt[0x38 / 8])(self, mode, payload);
    }
}

// ============================================================================
// Batch 10 — Material_Bind (`0x0e571d0`), AnimParams (`0x0eddff0` / `0x0edfb60`)
// ============================================================================

// [36] 0x0edfb60 (85 B) — Material_EvalAnimParamSlot
void PS4_SYSV_ABI GameEngine_Material_EvalAnimParamSlot(u8* slot, u8* draw_ctx) noexcept {
    const std::int32_t idx = *reinterpret_cast<const std::int32_t*>(slot + 0x00);
    if (idx < 0) {
        return;
    }
    const float cur_t = *reinterpret_cast<const float*>(draw_ctx + 0x48);
    const float prev_t = *reinterpret_cast<const float*>(slot + 0x10);
    const float scale = *reinterpret_cast<const float*>(draw_ctx + 0xf0);
    const float acc = (cur_t - prev_t) * scale + *reinterpret_cast<const float*>(slot + 0x0c);
    *reinterpret_cast<float*>(slot + 0x0c) = acc;
    *reinterpret_cast<float*>(slot + 0x10) = cur_t;
    if (static_cast<std::uint32_t>(idx) > 0x13u) {
        return;
    }
    const float u = acc * *reinterpret_cast<const float*>(slot + 0x04);
    const float v = acc * *reinterpret_cast<const float*>(slot + 0x08);
    std::uint32_t u_bits = 0u, v_bits = 0u;
    std::memcpy(&u_bits, &u, 4u);
    std::memcpy(&v_bits, &v, 4u);
    *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x4c) |= (1u << static_cast<std::uint32_t>(idx));
    *reinterpret_cast<std::uint64_t*>(draw_ctx + static_cast<std::size_t>(idx) * 8u + 0x50) =
        (static_cast<std::uint64_t>(v_bits) << 32u) | static_cast<std::uint64_t>(u_bits);
}

// [37] 0x0eddff0 (90 B) — Material_UpdateAnimParams (O(popcount) __builtin_ctz bitmask loop)
void PS4_SYSV_ABI GameEngine_Material_UpdateAnimParams(u8* anim_holder, u8* draw_ctx) noexcept {
    std::uint32_t mask = *reinterpret_cast<const std::uint32_t*>(anim_holder + 0x104) & 0xFFFFu;
    u8* const slots = anim_holder + 0x108;
    while (mask != 0u) {
        const std::uint32_t bit = static_cast<std::uint32_t>(__builtin_ctz(mask));
        mask &= (mask - 1u);
        GameEngine_Material_EvalAnimParamSlot(slots + static_cast<std::size_t>(bit) * 0x14u,
                                              draw_ctx);
    }
}

// [38] 0x0e571d0 (355 B) — Material_Bind (`mat@0x0e571d0` = 0.66..0.74 ms, 568..700 calls/f)
std::uint8_t PS4_SYSV_ABI GameEngine_Material_Bind(u8* mat, std::uint32_t sub_mat_id,
                                                   u8* draw_ctx) noexcept {
    if (*reinterpret_cast<void* const*>(mat + 0x80) == nullptr) {
        return 0u;
    }

    const bool xray =
        Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(mat) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    void* const ctx10 = *reinterpret_cast<void**>(draw_ctx + 0x10);
    const std::uint32_t m1b0 = *reinterpret_cast<const std::uint32_t*>(mat + 0x1b0);
    std::uint32_t tess = 0u;
    if (m1b0 == 1u) {
        tess = (mat[0x1b4] == 0u) ? 1u : 2u;
    } else if (m1b0 == 2u) {
        tess = (mat[0x1b4] == 0u) ? 3u : 4u;
    }

    const std::uint8_t f178 = static_cast<std::uint8_t>((draw_ctx[0x178] >> 4u) & 1u);
    const std::uint32_t pass_kind = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x1c);
    bool suppress_tess = false;
    if (mat[0x26] != 0u) {
        if (pass_kind == 1u || pass_kind == 0x13u) {
            suppress_tess = true;
        } else {
            suppress_tess = (*reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x18) != 0u) ||
                            (f178 != 0u);
        }
    } else {
        if (pass_kind <= 0x13u && ((0x80052u >> pass_kind) & 1u) != 0u) {
            suppress_tess = true;
        } else {
            suppress_tess = (*reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x18) != 0u) ||
                            (f178 != 0u);
        }
    }

    const std::uint32_t resolved_tess = (tess != 0u && !suppress_tess) ? tess : 0u;
    *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x20) = resolved_tess;

    bool run_tex_bind = true;
    if (resolved_tess != 2u && resolved_tess != 4u && pass_kind <= 6u &&
        ((0x54u >> pass_kind) & 1u) != 0u) {
        using GetMatInfoFn = u8*(PS4_SYSV_ABI*)(void*);
        auto* mvt = *reinterpret_cast<void** const*>(mat);
        u8* info = reinterpret_cast<GetMatInfoFn>(mvt[0x38 / 8])(mat);
        if (info != nullptr && *reinterpret_cast<const std::uint32_t*>(info + 0x8c) == 0u) {
            const std::int8_t b2b1 = static_cast<std::int8_t>(draw_ctx[0x2b1]);
            if ((b2b1 != 0 && (b2b1 != -1 || draw_ctx[0x2b0] != 0u)) ||
                (*reinterpret_cast<const float*>(draw_ctx + 0x2fc) >= 1.0f)) {
                run_tex_bind = false;
            }
        }
    }

    if (run_tex_bind) {
        GameEngine_Material_UpdateAnimParams(mat + 0xe0, draw_ctx);
        u8* const ovr = *reinterpret_cast<u8**>(draw_ctx + 0x198);
        const std::uint64_t tt0 = xray ? __rdtsc() : 0ULL;
        if (ovr != nullptr) {
            GameEngine_Material_BindTexturesOvr(mat + 0xb0, draw_ctx, ovr);
            if (xray) [[unlikely]] {
                const std::uint64_t tt1 = __rdtsc();
                if (tt1 >= tt0) RecordCmd294Sample((0x05ULL << 56u) | 0x0e557f0ULL, tt1 - tt0);
            }
        } else {
            GameEngine_Material_BindTextures(mat + 0xb0, draw_ctx);
            if (xray) [[unlikely]] {
                const std::uint64_t tt1 = __rdtsc();
                if (tt1 >= tt0) RecordCmd294Sample((0x05ULL << 56u) | 0x0e553b0ULL, tt1 - tt0);
            }
        }
    }

    const std::uint64_t ts0 = xray ? __rdtsc() : 0ULL;
    const std::uint8_t ok =
        GameEngine_Material_BindShadersAndStates(mat, ctx10, sub_mat_id, draw_ctx);
    if (xray) [[unlikely]] {
        const std::uint64_t ts1 = __rdtsc();
        if (ts1 >= ts0) RecordCmd294Sample((0x05ULL << 56u) | 0x0e573d0ULL, ts1 - ts0);
    }
    return ok;
}

} // extern "C"

// ============================================================================
// Batch 11 — WorldModelNode_EmitToPass (`0x01d213b0`), Material Texture Binders
// (`0x0e557f0` / `0x0e553b0`), & Material Shader/State Binder (`0x0e573d0`)
// ============================================================================

namespace {

[[gnu::always_inline]] inline void SetGnmStageSrDirty1(u8* dirty_pair, std::uint32_t slot) noexcept {
    if (slot < 64u) {
        *reinterpret_cast<std::uint64_t*>(dirty_pair) |= (1ULL << slot);
    } else if (slot < 128u) {
        *reinterpret_cast<std::uint64_t*>(dirty_pair + 8u) |= (1ULL << (slot - 64u));
    }
}

[[gnu::always_inline]] inline bool FlverMaterialHasActiveAnimParam(const u8* fm) noexcept {
    u8* const* cur = *reinterpret_cast<u8* const* const*>(fm + 0xb8);
    u8* const* const end = *reinterpret_cast<u8* const* const*>(fm + 0xc0);
    using AnimCheckFn = std::uint8_t(PS4_SYSV_ABI*)(void*);
    for (; cur != end; ++cur) {
        u8* p = *cur;
        auto* pvt = *reinterpret_cast<void** const*>(p);
        if (reinterpret_cast<AnimCheckFn>(pvt[0x40 / 8])(p) != 0u) {
            return true;
        }
    }
    return false;
}

inline std::atomic<bool> g_legacy_gbuf_plain_probe_done{false};
inline std::atomic<bool> g_legacy_gbuf_ovr_probe_done{false};
inline std::atomic<std::uint64_t> g_legacy_gbuf_plain_seen{0u};

inline std::uint64_t ProbeExtractSrvVa(const void* srv, bool& out_is_srgb) noexcept {
    out_is_srgb = false;
    if (!srv) {
        return 0ULL;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(srv);
    const std::uintptr_t expected_vtbl =
        reinterpret_cast<std::uintptr_t>(GuestPtr<const void>(0x0535f460ULL));
    if (*reinterpret_cast<const std::uintptr_t*>(bytes) != expected_vtbl) {
        return 0ULL;
    }
    const std::uint64_t q0 = *reinterpret_cast<const std::uint64_t*>(bytes + 0x10u);
    const std::uint64_t q1 = *reinterpret_cast<const std::uint64_t*>(bytes + 0x18u);
    if (((q1 >> 60u) & 0xFu) != 9u) {
        return 0ULL;
    }
    const std::uint32_t dfmt = static_cast<std::uint32_t>((q0 >> 52u) & 0x3Fu);
    const std::uint32_t nfmt = static_cast<std::uint32_t>((q0 >> 58u) & 0xFu);
    out_is_srgb = (nfmt == 9u) && (dfmt == 1u || dfmt == 3u || dfmt == 10u || dfmt == 35u ||
                                   dfmt == 36u || dfmt == 37u || dfmt == 41u);
    return (q0 & ((1ULL << 38u) - 1ULL)) << 8u;
}

template <bool kHasOverride>
[[gnu::always_inline]] inline std::uint8_t MaterialBindTexturesImpl(u8* tex_list, u8* draw_ctx,
                                                                    u8* ovr) noexcept {
    const std::uint32_t pass_kind_dbg = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x1cu);
    bool want_tex_probe = false;
    if (pass_kind_dbg == 0x0fu) {
        Vulkan::NoteLegacyGbufTexBind(kHasOverride);
        if constexpr (kHasOverride) {
            want_tex_probe = !g_legacy_gbuf_ovr_probe_done.load(std::memory_order_relaxed);
        } else {
            if (!g_legacy_gbuf_plain_probe_done.load(std::memory_order_relaxed)) [[unlikely]] {
                if (g_legacy_gbuf_plain_seen.fetch_add(1u, std::memory_order_relaxed) >= 200u) {
                    want_tex_probe = true;
                }
            }
        }
    }
    const void* probe_default_obj = nullptr;
    if (want_tex_probe) [[unlikely]] {
        if (u8* const dev = *GuestPtr<u8*>(0x055406c8ULL)) {
            probe_default_obj = *reinterpret_cast<void* const*>(dev + 0x248u);
        }
    }
    std::uint64_t probe_diff0_va = 0ULL;
    std::uint64_t probe_norm0_va = 0ULL;
    std::uint64_t probe_slot_diff0_va = 0ULL;
    std::uint64_t probe_slot_norm0_va = 0ULL;
    std::uint32_t probe_flags = 0u;

    u8* const cmd_ctx = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(draw_ctx + 0x08));
    u8* const base0 = *reinterpret_cast<u8**>(tex_list + 0x08);
    u8* const end0 = *reinterpret_cast<u8**>(tex_list + 0x10);
    const std::int32_t count = static_cast<std::int32_t>((end0 - base0) / 0x38);

    alignas(16) float uv_cb[25][4]{};
    bool any_gs_bound = false;

    if (count > 0) {
        using GetTexOvrFn = u8*(PS4_SYSV_ABI*)(void*, std::uint32_t);
        using GetTexObjFn = u8*(PS4_SYSV_ABI*)(void*);
        using GetSrvFn = void*(PS4_SYSV_ABI*)(void*);

        for (std::int32_t i = 0; i < count; ++i) {
            u8* const base = *reinterpret_cast<u8**>(tex_list + 0x08);
            u8* const entry = base + static_cast<std::size_t>(i) * 0x38u;
            const std::int32_t slot = *reinterpret_cast<const std::int32_t*>(entry + 0x00);

            u8* tex_wrap = nullptr;
            bool probe_used_ovr = false;
            u8* probe_slot_obj = nullptr;
            if constexpr (kHasOverride) {
                const std::uint32_t ovr_key = *reinterpret_cast<const std::uint32_t*>(entry + 0x28);
                auto* ovt = *reinterpret_cast<void** const*>(ovr);
                tex_wrap = reinterpret_cast<GetTexOvrFn>(ovt[0x18 / 8])(ovr, ovr_key);
                if (tex_wrap != nullptr) {
                    probe_used_ovr = true;
                    if (want_tex_probe) [[unlikely]] {
                        u8* const cur_entry = *reinterpret_cast<u8**>(tex_list + 0x08) +
                                              static_cast<std::size_t>(i) * 0x38u;
                        probe_slot_obj = *reinterpret_cast<u8**>(cur_entry + 0x08);
                    }
                } else {
                    u8* const cur_entry =
                        *reinterpret_cast<u8**>(tex_list + 0x08) + static_cast<std::size_t>(i) * 0x38u;
                    u8* slot_obj = *reinterpret_cast<u8**>(cur_entry + 0x08);
                    probe_slot_obj = slot_obj;
                    auto* svt = *reinterpret_cast<void** const*>(slot_obj);
                    tex_wrap = reinterpret_cast<GetTexObjFn>(svt[0x18 / 8])(slot_obj);
                }
            } else {
                u8* slot_obj = *reinterpret_cast<u8**>(entry + 0x08);
                probe_slot_obj = slot_obj;
                auto* svt = *reinterpret_cast<void** const*>(slot_obj);
                tex_wrap = reinterpret_cast<GetTexObjFn>(svt[0x18 / 8])(slot_obj);
            }

            const std::uint32_t tex_type = *reinterpret_cast<const std::uint32_t*>(
                *reinterpret_cast<u8**>(tex_list + 0x08) + static_cast<std::size_t>(i) * 0x38u + 0x10u);
            if (tex_type == 8u && draw_ctx[0xf4] != 0u) {
                continue;
            }

            auto* wvt = *reinterpret_cast<void** const*>(tex_wrap);
            void* const srv = reinterpret_cast<GetSrvFn>(wvt[0x18 / 8])(tex_wrap);

            if (want_tex_probe && (tex_type == 1u || tex_type == 5u)) [[unlikely]] {
                bool is_srgb = false;
                const std::uint64_t va = ProbeExtractSrvVa(srv, is_srgb);
                if (probe_default_obj != nullptr && probe_slot_obj == probe_default_obj) {
                    probe_flags |= 4u;
                }
                if (tex_type == 1u && probe_diff0_va == 0ULL && va != 0ULL) {
                    probe_diff0_va = va;
                    if constexpr (kHasOverride) {
                        if (probe_used_ovr) probe_flags |= 1u;
                        if (probe_slot_obj) {
                            auto* svt2 = *reinterpret_cast<void** const*>(probe_slot_obj);
                            if (u8* tw2 = reinterpret_cast<GetTexObjFn>(svt2[0x18 / 8])(probe_slot_obj)) {
                                auto* wvt2 = *reinterpret_cast<void** const*>(tw2);
                                bool s2 = false;
                                probe_slot_diff0_va =
                                    ProbeExtractSrvVa(reinterpret_cast<GetSrvFn>(wvt2[0x18 / 8])(tw2), s2);
                            }
                        }
                    } else {
                        if (is_srgb) probe_flags |= 1u;
                    }
                } else if (tex_type == 5u && probe_norm0_va == 0ULL && va != 0ULL) {
                    probe_norm0_va = va;
                    if constexpr (kHasOverride) {
                        if (probe_used_ovr) probe_flags |= 2u;
                        if (probe_slot_obj) {
                            auto* svt2 = *reinterpret_cast<void** const*>(probe_slot_obj);
                            if (u8* tw2 = reinterpret_cast<GetTexObjFn>(svt2[0x18 / 8])(probe_slot_obj)) {
                                auto* wvt2 = *reinterpret_cast<void** const*>(tw2);
                                bool s2 = false;
                                probe_slot_norm0_va =
                                    ProbeExtractSrvVa(reinterpret_cast<GetSrvFn>(wvt2[0x18 / 8])(tw2), s2);
                            }
                        }
                    } else {
                        if (is_srgb) probe_flags |= 2u;
                    }
                }
            }

            const std::uint32_t uslot = static_cast<std::uint32_t>(slot);
            const std::uint32_t uslot_end = uslot + 1u;

            // Bind PS SRV slot (inlined 0x21692e0 DSSetShaderResourcesDirtyMask for count=1).
            *reinterpret_cast<void**>(cmd_ctx + static_cast<std::size_t>(uslot) * 8u + 0x788u) = srv;
            auto& ps_lo = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x960u);
            if (ps_lo >= uslot) ps_lo = uslot;
            auto& ps_hi = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x964u);
            if (ps_hi <= uslot_end) ps_hi = uslot_end;
            u8* const gnm = *reinterpret_cast<u8**>(cmd_ctx + 0x08u);
            SetGnmStageSrDirty1(gnm + 0x1968u, uslot);
            *reinterpret_cast<void**>(gnm + static_cast<std::size_t>(uslot) * 8u + 0xd128u) = srv;

            // Optionally bind GS/DS SRV slot (inlined 0x2168f60 GSSetShaderResourcesDirtyMask).
            if (tex_type == 0xbu || (draw_ctx[0xf5] != 0u && tex_type == 5u) ||
                ((entry[0x34] & 4u) != 0u)) {
                *reinterpret_cast<void**>(cmd_ctx + static_cast<std::size_t>(uslot) * 8u + 0xd58u) =
                    srv;
                auto& gs_lo = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0xf30u);
                if (gs_lo >= uslot) gs_lo = uslot;
                auto& gs_hi = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0xf34u);
                if (gs_hi < uslot_end) gs_hi = uslot_end;
                u8* const gnm2 = *reinterpret_cast<u8**>(cmd_ctx + 0x08u);
                SetGnmStageSrDirty1(gnm2 + 0xce8u, uslot);
                *reinterpret_cast<void**>(gnm2 + static_cast<std::size_t>(uslot) * 8u + 0xc738u) =
                    srv;
                any_gs_bound = true;
            }

            if ((*reinterpret_cast<const std::int32_t*>(draw_ctx + 0x28u) >= 0 && slot < 0x19) ||
                entry[0x2c] != 0u) {
                const float sx = *reinterpret_cast<const float*>(entry + 0x14u);
                const float sy = *reinterpret_cast<const float*>(entry + 0x18u);
                float off_u = (1.0f - sx) * 0.5f;
                float off_v = (1.0f - sy) * 0.5f;
                const std::uint32_t anim_mask =
                    *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x4cu);
                if (((anim_mask >> (uslot & 31u)) & 1u) != 0u) {
                    off_u += *reinterpret_cast<const float*>(
                        draw_ctx + static_cast<std::size_t>(uslot) * 8u + 0x50u);
                    off_v += *reinterpret_cast<const float*>(
                        draw_ctx + static_cast<std::size_t>(uslot) * 8u + 0x54u);
                }
                std::int32_t uv_idx = *reinterpret_cast<const std::int32_t*>(entry + 0x30u);
                if (uv_idx == -1) {
                    uv_idx = slot;
                }
                if (static_cast<std::uint32_t>(uv_idx) <= 0x18u) {
                    uv_cb[uv_idx][0] = sx;
                    uv_cb[uv_idx][1] = sy;
                    uv_cb[uv_idx][2] = off_u;
                    uv_cb[uv_idx][3] = off_v;
                }
            }
        }
    }

    if (want_tex_probe && (probe_diff0_va != 0ULL || probe_norm0_va != 0ULL)) [[unlikely]] {
        if constexpr (kHasOverride) {
            if (!g_legacy_gbuf_ovr_probe_done.exchange(true, std::memory_order_acq_rel)) {
                Vulkan::RecordLegacyGbufOvrProbe(probe_diff0_va, probe_norm0_va,
                                                 probe_slot_diff0_va, probe_slot_norm0_va,
                                                 probe_flags);
            }
        } else if (probe_diff0_va != 0ULL && probe_norm0_va != 0ULL) {
            if (!g_legacy_gbuf_plain_probe_done.exchange(true, std::memory_order_acq_rel)) {
                Vulkan::RecordLegacyGbufPlainProbe(probe_diff0_va, probe_norm0_va, probe_flags);
            }
        }
    }

    const std::int32_t cb_slot0 = *reinterpret_cast<const std::int32_t*>(draw_ctx + 0x28u);
    if (cb_slot0 >= 0) {
        using GetUvCbFn = u8*(PS4_SYSV_ABI*)(void*, std::int32_t);
        auto* dvt = *reinterpret_cast<void** const*>(draw_ctx);
        u8* const cb_res = reinterpret_cast<GetUvCbFn>(dvt[0x18 / 8])(draw_ctx, cb_slot0);

        using UpdateSubresFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                                   const void*, std::uint32_t, std::uint32_t);
        u8* const gnm_u = *reinterpret_cast<u8**>(cmd_ctx + 0x08u);
        ResolveFn<UpdateSubresFn>(0x2168a20ULL)(gnm_u, gnm_u + 0xb730u, cb_res, 0u, 0u, uv_cb, 0u,
                                                0u);

        const std::uint32_t ps_cb =
            static_cast<std::uint32_t>(*reinterpret_cast<const std::int32_t*>(draw_ctx + 0x28u));
        *reinterpret_cast<u8**>(cmd_ctx + static_cast<std::size_t>(ps_cb) * 8u + 0x968u) = cb_res;
        auto& cb_lo = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9d8u);
        if (cb_lo >= ps_cb) cb_lo = ps_cb;
        auto& cb_hi = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0x9dcu);
        if (cb_hi < ps_cb + 1u) cb_hi = ps_cb + 1u;

        // Inlined 0x2169370 DSSetConstantBuffersDirtyMask for count=1.
        u8* const gnm_ps = *reinterpret_cast<u8**>(cmd_ctx + 0x08u);
        *reinterpret_cast<std::uint64_t*>(gnm_ps + 0x1978u) |= (1ULL << ((ps_cb + 0x10u) & 63u));
        MarkGnmResourceUsage(cb_res, (1ULL << (ps_cb & 63u)) | 0x100000ULL);
        *reinterpret_cast<u8**>(gnm_ps + static_cast<std::size_t>(ps_cb) * 8u + 0xd528u) = cb_res;

        if (any_gs_bound) {
            const std::uint32_t gs_cb =
                static_cast<std::uint32_t>(*reinterpret_cast<const std::int32_t*>(draw_ctx + 0x28u));
            *reinterpret_cast<u8**>(cmd_ctx + static_cast<std::size_t>(gs_cb) * 8u + 0xf38u) =
                cb_res;
            auto& gcb_lo = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0xfa8u);
            if (gcb_lo >= gs_cb) gcb_lo = gs_cb;
            auto& gcb_hi = *reinterpret_cast<std::uint32_t*>(cmd_ctx + 0xfacu);
            if (gcb_hi < gs_cb + 1u) gcb_hi = gs_cb + 1u;

            // Inlined 0x2168ff0 GSSetConstantBuffersDirtyMask for count=1.
            u8* const gnm_gs = *reinterpret_cast<u8**>(cmd_ctx + 0x08u);
            *reinterpret_cast<std::uint64_t*>(gnm_gs + 0xcf8u) |= (1ULL << ((gs_cb + 0x10u) & 63u));
            MarkGnmResourceUsage(cb_res, (1ULL << (gs_cb & 63u)) | 0x40000ULL);
            *reinterpret_cast<u8**>(gnm_gs + static_cast<std::size_t>(gs_cb) * 8u + 0xcb38u) =
                cb_res;
        }
    }

    return 1u;
}

} // namespace

extern "C" {

// [39] 0x01d213b0 (484 B) — WorldModelNode_EmitToPass (`emit@0x01d213b0` = 1.06 ms, 1,037 calls/f)
void PS4_SYSV_ABI GameEngine_WorldModelNode_EmitToPass(u8* entity, u8* pass_ctx) noexcept {
    if ((entity[0x210] & 0x7u) != 0x7u) {
        return;
    }

    u8** const p_mgr = GuestPtr<u8*>(0x5540298ULL);
    auto get_group_mgr = [p_mgr]() noexcept -> u8* {
        u8* mgr = *p_mgr;
        if (mgr == nullptr) [[unlikely]] {
            using AssertFn =
                void(PS4_SYSV_ABI*)(const char*, std::uint32_t, const char*, const char*);
            ResolveFn<AssertFn>(0x20b55b0ULL)(
                GuestPtr<const char>(0x493b369ULL), 0xb1u,
                GuestPtr<const char>(0x493b3bdULL), GuestPtr<const char>(0x493b1e1ULL));
            mgr = *p_mgr;
        }
        return mgr;
    };

    const u8* dg_lo = nullptr;
    const u8* dg_hi = nullptr;
    u8* cached_mgr = nullptr;
    if (const u8* p70 = *reinterpret_cast<const u8* const*>(entity + 0x70)) {
        dg_lo = p70 + 0x08;
        dg_hi = p70 + 0x18;
    } else {
        cached_mgr = get_group_mgr();
        if (const u8* m10 = *reinterpret_cast<const u8* const*>(cached_mgr + 0x10)) {
            dg_lo = m10 + 0x4e0;
            dg_hi = m10 + 0x4f0;
        } else {
            const u8* def_dg = GuestPtr<const u8>(0x553e970ULL);
            dg_lo = def_dg;
            dg_hi = def_dg + 0x10;
        }
    }

    // SSE2 256-bit DrawGroup mask test (replaces 25 scalar shift/cmp/vpextrq instructions).
    const u8* const ref_dg = GuestPtr<const u8>(0x553e950ULL);
    const __m128i m_lo = _mm_and_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(dg_lo)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(entity + 0x224)));
    if (_mm_movemask_epi8(
            _mm_cmpeq_epi32(m_lo, _mm_loadu_si128(reinterpret_cast<const __m128i*>(ref_dg)))) ==
        0xFFFF) {
        const __m128i m_hi = _mm_and_si128(
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(dg_hi)),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(entity + 0x234)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(
                m_hi, _mm_loadu_si128(reinterpret_cast<const __m128i*>(ref_dg + 0x10)))) ==
            0xFFFF) {
            return;
        }
    }

    // SSE2 128-bit DispGroup mask test.
    if (cached_mgr == nullptr) {
        cached_mgr = get_group_mgr();
    }
    const u8* disp_ptr = nullptr;
    if (const u8* m10 = *reinterpret_cast<const u8* const*>(cached_mgr + 0x10)) {
        disp_ptr = m10 + 0x500;
    } else {
        disp_ptr = GuestPtr<const u8>(0x553e940ULL);
    }
    const __m128i d_and = _mm_and_si128(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(disp_ptr)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(entity + 0x214)));
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(
            d_and,
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(GuestPtr<const u8>(0x553e930ULL))))) ==
        0xFFFF) {
        return;
    }

    const bool xray =
        Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(entity) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    const bool opt_emit = NativeOptActive();
    const std::uintptr_t vma_map_emit = ResolveVma(0x1d6f9d0ULL);
    using EmitItemFn = void(PS4_SYSV_ABI*)(void* item, void* pass_ctx, void* entity);
    u8* head = *reinterpret_cast<u8**>(entity + 0x88);
    u8* node = *reinterpret_cast<u8**>(head);
    while (node != head) {
        u8* const item = *reinterpret_cast<u8**>(node + 0x10);
        if (item != nullptr) {
            auto* ivt = *reinterpret_cast<void** const*>(item);
            void* const fn = ivt[0x60 / 8];
            const bool direct_map =
                opt_emit && (reinterpret_cast<std::uintptr_t>(fn) == vma_map_emit);
            if (xray) [[unlikely]] {
                const std::uint64_t t0 = __rdtsc();
                if (direct_map) {
                    GameEngine_MapModelObj_EmitToPass(item, pass_ctx, entity);
                } else {
                    reinterpret_cast<EmitItemFn>(fn)(item, pass_ctx, entity);
                }
                const std::uint64_t t1 = __rdtsc();
                if (t1 >= t0) RecordCmd294Sample(MakeCmd294Tag(0xF5ULL, fn), t1 - t0);
            } else {
                if (direct_map) {
                    GameEngine_MapModelObj_EmitToPass(item, pass_ctx, entity);
                } else {
                    reinterpret_cast<EmitItemFn>(fn)(item, pass_ctx, entity);
                }
            }
            head = *reinterpret_cast<u8**>(entity + 0x88);
        }
        node = *reinterpret_cast<u8**>(node);
    }
}

// [40] 0x0e557f0 (1,134 B) — Material_BindTexturesOvr
std::uint8_t PS4_SYSV_ABI GameEngine_Material_BindTexturesOvr(u8* tex_list, u8* draw_ctx,
                                                              u8* ovr) noexcept {
    return MaterialBindTexturesImpl<true>(tex_list, draw_ctx, ovr);
}

// [41] 0x0e553b0 (1,086 B) — Material_BindTextures
std::uint8_t PS4_SYSV_ABI GameEngine_Material_BindTextures(u8* tex_list, u8* draw_ctx) noexcept {
    return MaterialBindTexturesImpl<false>(tex_list, draw_ctx, nullptr);
}

// [42] 0x0e573d0 (1,567 B) — Material_BindShadersAndStates (`in@0xe573d0` = 0.34..0.46 ms, 551..626 calls/f)
std::uint8_t PS4_SYSV_ABI GameEngine_Material_BindShadersAndStates(u8* mat, void* ctx10,
                                                                   std::uint32_t sub_mat_id,
                                                                   u8* draw_ctx) noexcept {
    const bool xray =
        Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(mat) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    using GetMatInfoFn = u8*(PS4_SYSV_ABI*)(void*);
    auto* mvt0 = *reinterpret_cast<void** const*>(mat);
    u8* const mat_info = reinterpret_cast<GetMatInfoFn>(mvt0[0x38 / 8])(mat);
    const std::uint32_t info_8c =
        (mat_info != nullptr) ? *reinterpret_cast<const std::uint32_t*>(mat_info + 0x8c) : 0u;

    bool fade = false;
    const std::int8_t b2b1 = static_cast<std::int8_t>(draw_ctx[0x2b1]);
    if (b2b1 == 0 || (b2b1 == -1 && draw_ctx[0x2b0] == 0u)) {
        // Exact match to `vucomiss 1.0f, [r15+0x2fc]; jbe false` (true iff 1.0f > f).
        fade = (1.0f > *reinterpret_cast<const float*>(draw_ctx + 0x2fc));
    }

    const bool has_info_8c = (info_8c != 0u);
    const bool g_5122740_zero = (*GuestPtr<const u8>(0x5122740ULL) == 0u);
    const std::uint32_t pass_kind = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x1c);
    const std::uint32_t draw_flags = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x1d8);

    const bool is_pass_246 = (pass_kind == 2u || pass_kind == 4u || pass_kind == 6u);
    const bool bump_cond = (fade || has_info_8c) && is_pass_246;
    std::uint32_t arg7_base = (g_5122740_zero || has_info_8c) ? 1u : (fade ? 1u : 0u);
    if ((draw_flags & 0x8000u) != 0u || bump_cond) {
        arg7_base = 0u;
    }

    const std::uint32_t pass_variant = pass_kind + (bump_cond ? 1u : 0u);
    *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x100) = pass_variant;

    const std::uint32_t resolved_tess = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x20);
    const std::uint32_t f178 = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x178);
    std::uint32_t want_inst = (f178 >> 8u) & 1u;
    const std::uint32_t arg7 =
        (pass_variant > 9u && pass_variant < 16u && (draw_flags & 0x4000u) != 0u) ? 2u : arg7_base;

    if (resolved_tess != 0u && want_inst != 0u && (f178 & 0x200u) == 0u) {
        want_inst = 0u;
    }
    const std::uint32_t arg8 = ((f178 & 0x40u) == 0u) ? 1u : 0u;

    struct ShaderPermOut {
        void* p00;
        void* p08;
        void* p10;
        void* p18;
        void* p20;
        std::uint32_t u28;
        std::uint32_t u2c;
    };
    static_assert(sizeof(ShaderPermOut) == 0x30u);

    using GetShaderPermFn = void(PS4_SYSV_ABI*)(ShaderPermOut*, void*, std::uint32_t, std::uint32_t,
                                                std::uint32_t, void*, std::uint32_t, std::uint32_t,
                                                std::uint32_t);
    ShaderPermOut perm{};
    {
        void* const smgr = *reinterpret_cast<void**>(mat + 0x80);
        auto* svt = *reinterpret_cast<void** const*>(smgr);
        void* const pfn = svt[0x18 / 8];
        const std::uint64_t tp0 = xray ? __rdtsc() : 0ULL;
        reinterpret_cast<GetShaderPermFn>(pfn)(&perm, smgr, sub_mat_id, pass_variant, resolved_tess,
                                               mat, arg7, arg8, want_inst);
        if (xray) [[unlikely]] {
            const std::uint64_t tp1 = __rdtsc();
            if (tp1 >= tp0) RecordCmd294Sample(MakeCmd294Tag(0xF6ULL, pfn), tp1 - tp0);
        }
    }

    if ((perm.p00 == nullptr || perm.p08 == nullptr) && want_inst != 0u) {
        void* const smgr = *reinterpret_cast<void**>(mat + 0x80);
        auto* svt = *reinterpret_cast<void** const*>(smgr);
        void* const pfn = svt[0x18 / 8];
        const std::uint32_t pv_retry = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x100);
        const std::uint64_t tp0 = xray ? __rdtsc() : 0ULL;
        reinterpret_cast<GetShaderPermFn>(pfn)(&perm, smgr, sub_mat_id, pv_retry, resolved_tess,
                                               mat, arg7, arg8, 0u);
        if (xray) [[unlikely]] {
            const std::uint64_t tp1 = __rdtsc();
            if (tp1 >= tp0) RecordCmd294Sample(MakeCmd294Tag(0xF6ULL, pfn), tp1 - tp0);
        }
        want_inst = 0u;
    }

    if (perm.p00 == nullptr || perm.p08 == nullptr) {
        return 0u;
    }

    *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x100) = perm.u28;
    *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x104) = perm.u2c;
    *reinterpret_cast<std::uint32_t*>(draw_ctx + 0x108) = want_inst & 1u;

    const bool opt = NativeOptActive();
    {
        u8* const cc = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(draw_ctx + 0x08));
        using BindShaderProgFn = void(PS4_SYSV_ABI*)(void*, void*);
        const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
        if (opt) {
            GameEngine_Material_BindShaderProgram(reinterpret_cast<u8*>(&perm), cc);
        } else {
            ResolveFn<BindShaderProgFn>(0x292f510ULL)(&perm, cc);
        }
        if (xray) [[unlikely]] {
            const std::uint64_t t1 = __rdtsc();
            if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x292f510ULL, t1 - t0);
        }
    }

    u8* const state_blk = *reinterpret_cast<u8**>(draw_ctx + 0xf8);
    bool cached_anim_valid = false;
    bool cached_anim_val = false;
    u8* cached_anim_fm = nullptr;
    if (u8* const flver_mat = *reinterpret_cast<u8**>(mat + 0x88)) {
        const auto get_mat_name = [mat]() noexcept -> const void* {
            return (*reinterpret_cast<const std::uint64_t*>(mat + 0x58) >= 8u)
                       ? *reinterpret_cast<const void* const*>(mat + 0x40)
                       : static_cast<const void*>(mat + 0x40);
        };

        // Inlined 0x21c5860 GXFlverMaterialParamOverride_InitLookupContext (26 B).
        struct ParamLookupCtx {
            void* p00;
            const void* p08;
        };
        u8* const ctx1c0 = *reinterpret_cast<u8**>(draw_ctx + 0x1c0);
        ParamLookupCtx lctx{ctx1c0 ? *reinterpret_cast<void**>(ctx1c0 + 0x08) : nullptr,
                            get_mat_name()};
        *reinterpret_cast<void**>(draw_ctx + 0x1e0) = &lctx;

        using GetDrawCtx50Fn = void*(PS4_SYSV_ABI*)(void*);
        auto* dvt = *reinterpret_cast<void** const*>(draw_ctx);
        void* const dctx50 = reinterpret_cast<GetDrawCtx50Fn>(dvt[0x50 / 8])(draw_ctx);

        {
            using BindFlverParamsFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
            const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
            ResolveFn<BindFlverParamsFn>(0x21c3f60ULL)(flver_mat, state_blk, dctx50);
            if (xray) [[unlikely]] {
                const std::uint64_t t1 = __rdtsc();
                if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x21c3f60ULL, t1 - t0);
            }
        }

        u8* mat_cb_obj = nullptr;
        if (*reinterpret_cast<void* const*>(mat + 0x98) != nullptr) {
            u8* const cc = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(draw_ctx + 0x08));
            const std::uint32_t slot_idx = *reinterpret_cast<const std::uint32_t*>(cc + 0x20a0);
            mat_cb_obj = *reinterpret_cast<u8**>(mat + 0xa0) +
                         static_cast<std::size_t>(slot_idx) * 40u;
        }

        if (mat_cb_obj == nullptr) {
            u8* const light_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
            u8* const def_cb = *reinterpret_cast<u8**>(
                *reinterpret_cast<u8**>(light_mgr + 0x6070) + 0x258);
            u8* const cc = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(draw_ctx + 0x08));
            *reinterpret_cast<u8**>(cc + 0x978) = def_cb;
            auto& cb_lo = *reinterpret_cast<std::uint32_t*>(cc + 0x9d8);
            if (cb_lo >= 2u) cb_lo = 2u;
            auto& cb_hi = *reinterpret_cast<std::uint32_t*>(cc + 0x9dc);
            if (cb_hi < 3u) cb_hi = 3u;
            // Inlined 0x2169370 DSSetConstantBuffersDirtyMask(gnm, ..., slot=2, count=1).
            u8* const gnm = *reinterpret_cast<u8**>(cc + 0x08);
            *reinterpret_cast<std::uint64_t*>(gnm + 0x1978) |= (1ULL << 18u);
            MarkGnmResourceUsage(def_cb, (1ULL << 2u) | 0x100000ULL);
            *reinterpret_cast<u8**>(gnm + 0xd538) = def_cb;
        } else {
            if (void* const p188 = *reinterpret_cast<void**>(draw_ctx + 0x188)) {
                void* d50 = dctx50;
                if (!opt) {
                    auto* dvt2 = *reinterpret_cast<void** const*>(draw_ctx);
                    d50 = reinterpret_cast<GetDrawCtx50Fn>(dvt2[0x50 / 8])(draw_ctx);
                }
                using SubEdb160Fn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*, const void*,
                                                        void*);
                const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
                ResolveFn<SubEdb160Fn>(0x0edb160ULL)(p188, mat_cb_obj, ctx10, d50, get_mat_name(),
                                                     *reinterpret_cast<void**>(mat + 0x88));
                if (xray) [[unlikely]] {
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x0edb160ULL, t1 - t0);
                }
            }
            {
                using SubEdca60Fn = void(PS4_SYSV_ABI*)(void*, void*, void*, const void*);
                const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
                if (opt) {
                    GameEngine_Material_ApplyParamOverridesAndBind(
                        mat + 0xe0, mat_cb_obj, *reinterpret_cast<u8**>(draw_ctx + 0x1c0),
                        get_mat_name());
                } else {
                    ResolveFn<SubEdca60Fn>(0x0edca60ULL)(
                        mat + 0xe0, mat_cb_obj, *reinterpret_cast<void**>(draw_ctx + 0x1c0),
                        get_mat_name());
                }
                if (xray) [[unlikely]] {
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x0edca60ULL, t1 - t0);
                }
            }
            if (mat[0x1d] != 0u) {
                const std::uint32_t f170 = *reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x170);
                const std::uint32_t v =
                    ((f170 & 0x100u) != 0u && (f170 & 0x400u) == 0u) ? 1u : 0u;
                // Inlined 0x0e4b0a0(mat_cb_obj, 8, 0, v).
                if (u8* const buf = *reinterpret_cast<u8**>(mat_cb_obj + 0x08)) {
                    *reinterpret_cast<std::uint32_t*>(buf + 0x80) = v;
                }
            }
            u8* mi2 = mat_info;
            if (!opt) {
                auto* mvt1 = *reinterpret_cast<void** const*>(mat);
                mi2 = reinterpret_cast<GetMatInfoFn>(mvt1[0x38 / 8])(mat);
            }
            if (mi2 != nullptr) {
                const bool has_anim = FlverMaterialHasActiveAnimParam(mi2);
                cached_anim_valid = true;
                cached_anim_val = has_anim;
                cached_anim_fm = mi2;
                const std::uint32_t no_anim = has_anim ? 0u : 1u;
                // Inlined 0x0e4b0a0(mat_cb_obj, 0, 0, no_anim).
                if (u8* const buf = *reinterpret_cast<u8**>(mat_cb_obj + 0x08)) {
                    *reinterpret_cast<std::uint32_t*>(buf + 0x00) = no_anim;
                }
            }
            {
                u8* const cc = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(draw_ctx + 0x08));
                using SubE4b0c0Fn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t,
                                                        std::uint32_t);
                const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
                if (opt) {
                    GameEngine_GXMaterialCB_UploadAndBind(mat_cb_obj, cc, 2u, 2u, 2u);
                } else {
                    ResolveFn<SubE4b0c0Fn>(0x0e4b0c0ULL)(mat_cb_obj, cc, 2u, 2u, 2u);
                }
                if (xray) [[unlikely]] {
                    const std::uint64_t t1 = __rdtsc();
                    if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x0e4b0c0ULL, t1 - t0);
                }
            }
        }

        {
            u8* const cc = *reinterpret_cast<u8**>(*reinterpret_cast<void**>(draw_ctx + 0x08));
            using SubEddd20Fn = void(PS4_SYSV_ABI*)(void*, void*, void*);
            const std::uint64_t t0 = xray ? __rdtsc() : 0ULL;
            ResolveFn<SubEddd20Fn>(0x0eddd20ULL)(mat + 0xe0, cc, draw_ctx);
            if (xray) [[unlikely]] {
                const std::uint64_t t1 = __rdtsc();
                if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x0eddd20ULL, t1 - t0);
            }
        }
    }

    // Blend/depth state selection (inlined 0x229cab0, 75 B).
    if ((mat[0x18] & 0x8du) == 0u ||
        (*reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x1d8) & 0x20400u) != 0u) {
        const u8* const fm = *reinterpret_cast<const u8* const*>(mat + 0x88);
        const bool use_alt = (draw_ctx[0x174] == 0u) || (fm != nullptr && fm[0x91] != 0u);
        u8* const gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
        u8* const state_tbl = *reinterpret_cast<u8**>(gx_dev + 0x250);
        *reinterpret_cast<void**>(state_blk + 0x20) =
            *reinterpret_cast<void**>(state_tbl + (use_alt ? 0x1d8 : 0x1d0));
        state_blk[0x30] |= 0x2u;
    } else {
        u8* const light_mgr = *GuestPtr<u8*>(0x5540dd8ULL);
        *reinterpret_cast<void**>(state_blk + 0x20) =
            *reinterpret_cast<void**>(light_mgr + ((mat[0x1c] != 0u) ? 0x65a0 : 0x6598));
        state_blk[0x30] |= 0x2u;
        const u8* const fm = *reinterpret_cast<const u8* const*>(mat + 0x88);
        std::uint8_t flags =
            ((draw_ctx[0x178] & 4u) != 0u && (fm == nullptr || fm[0x90] == 0u)) ? 1u : 0u;
        if (*reinterpret_cast<const std::uint32_t*>(draw_ctx + 0x1c) == 0xfu) {
            flags |= 8u;
        }
        if (mat[0x29] != 0u) {
            flags |= 4u;
        } else if (mat[0x25] != 0u) {
            flags |= 2u;
        }
        state_blk[0x28] = flags;
    }

    // Recompute material classification bitfield at mat + 0x18 (inlined 0x21c4200/0x21c4250/0x0edf990).
    std::uint32_t cls = 1u;
    if (u8* const fm = *reinterpret_cast<u8**>(mat + 0x88)) {
        if (mat[0xe0] != 0u) {
            cls = 8u;
        } else if ((opt && cached_anim_valid && cached_anim_fm == fm)
                       ? cached_anim_val
                       : FlverMaterialHasActiveAnimParam(fm)) {
            cls = 2u;
        } else if (fm[0x148] != 0u) {
            cls = 0x40u;
        } else if (fm[0xa7] != 0u) {
            cls = 0x80u;
        } else if (*reinterpret_cast<const std::uint32_t*>(fm + 0x8c) != 0u) {
            cls = 4u;
        }
    }
    if (*reinterpret_cast<const std::uint32_t*>(mat + 0x18) != cls) {
        *reinterpret_cast<std::uint32_t*>(mat + 0x18) = cls;
        if (u8* const p78 = *reinterpret_cast<u8**>(mat + 0x78)) {
            using NotifyClsFn = void(PS4_SYSV_ABI*)(void*);
            auto* nvt = *reinterpret_cast<void** const*>(p78);
            reinterpret_cast<NotifyClsFn>(nvt[0x10 / 8])(p78);
        }
    }
    return 1u;
}

// ============================================================================
// Batch 12 — Scene Submission Core: GXLinearBuf (`0x00e45620`/`0x00e45560`),
// Zero-Div GXCmdStream_AllocCmd (`0x02289bb0`), GXCmdQueue_PushOp3 (`0x0228e6a0`),
// & InstancingManager_AddInstance (`0x02259f10`)
// ============================================================================

// [43] 0x00e45620 (34 B) — GXLinearBuf_Avail
std::size_t PS4_SYSV_ABI GameEngine_GXLinearBuf_Avail(const u8* buf,
                                                      std::uint32_t align) noexcept {
    const std::uintptr_t end = *reinterpret_cast<const std::uintptr_t*>(buf + 0x20);
    const std::uintptr_t cur = *reinterpret_cast<const std::uintptr_t*>(buf + 0x28);
    const std::uintptr_t a = static_cast<std::uintptr_t>(align);
    const std::uintptr_t aligned = (cur + a - 1u) & (~a + 1u);
    const std::int32_t diff = static_cast<std::int32_t>(end - aligned);
    return (diff < 0) ? 0u : static_cast<std::size_t>(diff);
}

// [44] 0x00e45560 (190 B) — GXLinearBuf_Alloc
u8* PS4_SYSV_ABI GameEngine_GXLinearBuf_Alloc(u8* buf, std::size_t bytes,
                                              std::uint32_t align) noexcept {
    const std::uintptr_t end = *reinterpret_cast<const std::uintptr_t*>(buf + 0x20);
    std::uintptr_t cur = *reinterpret_cast<const std::uintptr_t*>(buf + 0x28);
    const std::uintptr_t a = static_cast<std::uintptr_t>(align);
    const std::uintptr_t neg_a = ~a + 1u;
    const std::uintptr_t aligned0 = (cur + a - 1u) & neg_a;
    const std::int32_t diff = static_cast<std::int32_t>(end - aligned0);
    const std::size_t avail = (diff < 0) ? 0u : static_cast<std::size_t>(diff);

    if (avail < bytes) [[unlikely]] {
        const std::size_t chunk_sz =
            std::max<std::size_t>(*reinterpret_cast<const std::uint32_t*>(buf + 0x08), bytes);
        const std::size_t chunk_al =
            std::max<std::size_t>(*reinterpret_cast<const std::uint32_t*>(buf + 0x0c), a);
        void* const alloc = *reinterpret_cast<void**>(buf + 0x00);
        u8* const chunk = static_cast<u8*>(CallAllocAligned(alloc, chunk_sz, chunk_al));
        *reinterpret_cast<u8**>(buf + 0x18) = chunk;
        if (chunk == nullptr) [[unlikely]] {
            *reinterpret_cast<std::uint64_t*>(buf + 0x28) = 0ULL;
            *reinterpret_cast<std::uint64_t*>(buf + 0x20) = 0ULL;
            return nullptr;
        }
        *reinterpret_cast<std::uint32_t*>(buf + 0x10) += 1u;
        cur = reinterpret_cast<std::uintptr_t>(chunk);
        *reinterpret_cast<std::uintptr_t*>(buf + 0x20) = cur + chunk_sz;
        *reinterpret_cast<std::uintptr_t*>(buf + 0x28) = cur;
    } else if (cur == 0u) [[unlikely]] {
        return nullptr;
    }

    const std::uintptr_t res = (cur + a - 1u) & neg_a;
    *reinterpret_cast<std::uintptr_t*>(buf + 0x28) = res + bytes;
    *reinterpret_cast<std::uint32_t*>(buf + 0x14) += 1u;
    return reinterpret_cast<u8*>(res);
}

// [45] 0x02289bb0 (234 B) — GXCmdStream_AllocCmd (zero hardware `div` for power-of-2 align)
u8* PS4_SYSV_ABI GameEngine_GXCmdStream_AllocCmd(u8* stream, std::uint32_t op,
                                                 std::uint32_t payload_bytes,
                                                 std::size_t align) noexcept {
    const std::size_t aligned_len = static_cast<std::size_t>((payload_bytes + 7u) & 0xFFFFFFFCu);
    u8* const lin_buf = stream + 0x08;
    u8** chain_link = nullptr;

    if (*reinterpret_cast<void* const*>(stream + 0x20) != nullptr) [[likely]] {
        const std::size_t avail = GameEngine_GXLinearBuf_Avail(lin_buf, 4u);
        const std::size_t need = align + aligned_len + 8u;
        if (avail < need) [[unlikely]] {
            u8* const jmp_pkt = GameEngine_GXLinearBuf_Alloc(lin_buf, 0xcu, 4u);
            jmp_pkt[0] = 0xFEu;
            *reinterpret_cast<std::uint16_t*>(jmp_pkt + 2) = 0xcu;
            const std::uintptr_t rem4 = (reinterpret_cast<std::uintptr_t>(jmp_pkt) + 4u) & 3u;
            const std::uint8_t pad4 = rem4 ? static_cast<std::uint8_t>(4u - rem4) : 0u;
            jmp_pkt[1] = pad4;
            chain_link = reinterpret_cast<u8**>(jmp_pkt + 4u + pad4);
            *chain_link = nullptr;
        }
    }

    const std::size_t pkt_bytes = align + aligned_len - 4u;
    u8* const pkt = GameEngine_GXLinearBuf_Alloc(lin_buf, pkt_bytes, 4u);
    pkt[0] = static_cast<std::uint8_t>(op);
    *reinterpret_cast<std::uint16_t*>(pkt + 2) = static_cast<std::uint16_t>(pkt_bytes);

    const std::uintptr_t p4 = reinterpret_cast<std::uintptr_t>(pkt) + 4u;
    std::size_t rem = 0u;
    if ((align & (align - 1u)) == 0u) [[likely]] {
        rem = p4 & (align - 1u);
    } else {
        rem = p4 % align;
    }
    pkt[1] = rem ? static_cast<std::uint8_t>(align - rem) : 0u;

    if (chain_link != nullptr) [[unlikely]] {
        *chain_link = pkt;
    }
    return pkt;
}

// [46] 0x0228e6a0 (253 B) — GXCmdQueue_PushOp3 (direct AllocCmd + 63/64 inline PushItem)
void PS4_SYSV_ABI GameEngine_GXCmdQueue_PushOp3(u8* pass_ctx, void* obj,
                                                const void* arg16) noexcept {
    u8* const q = *reinterpret_cast<u8**>(pass_ctx + 0x450);
    u8* const pkt = GameEngine_GXCmdStream_AllocCmd(q, 3u, 0x18u, 4u);
    u8* dst = nullptr;

    if (pkt != nullptr) [[likely]] {
        if (pass_ctx[0x401] != 0u) {
            const std::uint32_t sk =
                (*reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x110) << 28u) |
                ((*reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114) & 0x3Fu) << 22u) |
                ((*reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x118) & 0x3Fu) << 16u) |
                static_cast<std::uint32_t>(
                    *reinterpret_cast<const std::uint16_t*>(pass_ctx + 0x11c));
            const std::uint8_t f11 = pass_ctx[0x403];
            const std::uint8_t f10 = (f11 != 0u) ? 0u : (pass_ctx[0x402] != 0u ? 1u : 0u);

            u8* const q2 = *reinterpret_cast<u8**>(pass_ctx + 0x450);
            const std::uint32_t cnt = *reinterpret_cast<const std::uint32_t*>(q2 + 0x7c);
            const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(q2 + 0x78);
            if (cnt < cap) [[likely]] {
                auto* const arr = *reinterpret_cast<GXCmdQueueItem**>(q2 + 0x70);
                arr[cnt].sort_key = sk;
                arr[cnt].stream = pkt;
                arr[cnt].flag10 = f10;
                arr[cnt].flag11 = f11;
                *reinterpret_cast<std::uint32_t*>(q2 + 0x7c) = cnt + 1u;
            } else {
                GXCmdQueueItem qitem{};
                qitem.sort_key = sk;
                qitem.stream = pkt;
                qitem.flag10 = f10;
                qitem.flag11 = f11;
                using PushItemFn = void(PS4_SYSV_ABI*)(void*, const void*);
                ResolveFn<PushItemFn>(0x2289ca0ULL)(q2, &qitem);
            }
            pass_ctx[0x401] = 0u;
        }
        dst = pkt + 4u + pkt[1];
    }

    *reinterpret_cast<void**>(dst + 0x00) = obj;
    std::memcpy(dst + 0x08, arg16, 16u);
}

// [47] 0x02259f10 (778 B) — InstancingManager_AddInstance (zero GetHeapProps + inline push_back)
void PS4_SYSV_ABI GameEngine_InstancingManager_AddInstance(u8* inst_mgr, void* item_ptr) noexcept {
    if (item_ptr == nullptr) [[unlikely]] {
        return;
    }

    const std::uint64_t key_ptr = *reinterpret_cast<const std::uint64_t*>(item_ptr);
    const std::int16_t key_sub =
        *reinterpret_cast<const std::int16_t*>(static_cast<const u8*>(item_ptr) + 0x18);

    u8* const head = *reinterpret_cast<u8**>(inst_mgr + 0x10);
    u8* node = *reinterpret_cast<u8**>(head + 0x08);
    u8* lb = head;
    while (node[0x19] == 0u) {
        const std::uint64_t nk = *reinterpret_cast<const std::uint64_t*>(node + 0x20);
        const std::int16_t ns = *reinterpret_cast<const std::int16_t*>(node + 0x28);
        if (nk < key_ptr || (nk == key_ptr && ns < key_sub)) {
            node = *reinterpret_cast<u8**>(node + 0x10);
        } else {
            lb = node;
            node = *reinterpret_cast<u8**>(node + 0x00);
        }
    }

    if (lb != head) {
        const std::uint64_t lk = *reinterpret_cast<const std::uint64_t*>(lb + 0x20);
        const std::int16_t ls = *reinterpret_cast<const std::int16_t*>(lb + 0x28);
        if (key_ptr > lk || (key_ptr == lk && key_sub >= ls)) {
            u8* const bucket = *reinterpret_cast<u8**>(lb + 0x30);
            void** const end_p = *reinterpret_cast<void***>(bucket + 0x10);
            void** const cap_p = *reinterpret_cast<void***>(bucket + 0x18);
            if (end_p < cap_p) [[likely]] {
                *end_p = item_ptr;
                *reinterpret_cast<void***>(bucket + 0x10) = end_p + 1;
            } else {
                using PushBackFn = void(PS4_SYSV_ABI*)(void*, void**);
                void* tmp = item_ptr;
                ResolveFn<PushBackFn>(0x225c0f0ULL)(bucket, &tmp);
            }
            return;
        }
    }

    // New bucket for (key_ptr, key_sub): preserve exact 3-object FromSoftware TLSF ownership.
    void* const heap = *GuestPtr<void*>(0x5540688ULL);
    u8* const bucket = static_cast<u8*>(CallAllocAligned(heap, 0x28u, 8u));
    if (bucket != nullptr) [[likely]] {
        if (!NativeOptActive()) {
            using GetHeapPropsFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t);
            auto* hvt = *reinterpret_cast<void** const*>(heap);
            alignas(8) u8 props[0x28]{};
            reinterpret_cast<GetHeapPropsFn>(hvt[0x20 / 8])(props, heap, 0u);
        }
        void** const arr = static_cast<void**>(CallAllocAligned(heap, 0x20u, 8u));
        arr[0] = item_ptr;
        *reinterpret_cast<void***>(bucket + 0x08) = arr;
        *reinterpret_cast<void***>(bucket + 0x10) = arr + 1;
        *reinterpret_cast<void***>(bucket + 0x18) = arr + 4;
        *reinterpret_cast<void**>(bucket + 0x20) = heap;
    }

    void* const tree_alloc = *reinterpret_cast<void**>(inst_mgr + 0x20);
    u8* const rb = static_cast<u8*>(CallAllocAligned(tree_alloc, 0x38u, 8u));
    *reinterpret_cast<u8**>(rb + 0x00) = head;
    *reinterpret_cast<u8**>(rb + 0x08) = head;
    *reinterpret_cast<u8**>(rb + 0x10) = head;
    rb[0x18] = 0u;
    rb[0x19] = 0u;
    *reinterpret_cast<std::uint64_t*>(rb + 0x20) = key_ptr;
    *reinterpret_cast<std::int16_t*>(rb + 0x28) = key_sub;
    *reinterpret_cast<u8**>(rb + 0x30) = bucket;

    alignas(8) u8 insert_out[16]{};
    using RbInsertFn = void(PS4_SYSV_ABI*)(void*, void*, const void*, void*);
    ResolveFn<RbInsertFn>(0x225c1d0ULL)(insert_out, inst_mgr + 0x08, rb + 0x20, rb);
}

// ============================================================================
// Batch 13 — Material_ApplyParamOverridesAndBind (`0x0edca60`),
// MapModelObj_EmitToPass (`0x1d6f9d0`), & SingleModelDraw_Op3 (`0x2250690`)
// ============================================================================

// [48] 0x00edca60 (597 B) — Material_ApplyParamOverridesAndBind
// Mode 2 avoids 0x280 memcpy + 2 heap vector copy-ctors/virtual frees whenever
// no ExParam override actually applies to this material (0x0edccc0 reads rdx strictly
// as const, as proven by the null-override path passing `self` directly).
void PS4_SYSV_ABI GameEngine_Material_ApplyParamOverridesAndBind(u8* self, void* mat_cb,
                                                                 u8* ovr_set,
                                                                 const void* mat_name) noexcept {
    using BindCbFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
    const auto bind_cb = ResolveFn<BindCbFn>(0x0edccc0ULL);

    if (ovr_set == nullptr) [[likely]] {
        bind_cb(self, mat_cb, self);
        return;
    }

    u8* const ovr_vec = *reinterpret_cast<u8**>(ovr_set + 0x08);
    const std::uint64_t diff =
        *reinterpret_cast<const std::uint64_t*>(ovr_vec + 0x10) -
        *reinterpret_cast<const std::uint64_t*>(ovr_vec + 0x08);
    const std::uint32_t count = static_cast<std::uint32_t>((diff >> 4u) * 0x38e38e39ULL);
    if (count == 0u) [[likely]] {
        bind_cb(self, mat_cb, self);
        return;
    }

    using FindByIdFn = const float*(PS4_SYSV_ABI*)(void*, const void*, std::uint32_t);
    using FindByHashFn = const float*(PS4_SYSV_ABI*)(void*, const void*, const void*);
    using HasExOvrFn = std::uint8_t(PS4_SYSV_ABI*)(void*, const void*);
    const auto find_by_id = ResolveFn<FindByIdFn>(0x21c5550ULL);
    const auto find_by_hash = ResolveFn<FindByHashFn>(0x21c57f0ULL);

    const bool opt = NativeOptActive();
    if (opt) {
        bool need_ex_copy = false;
        if (self[0x15] != 0u) {
            if (ResolveFn<HasExOvrFn>(0x21c4c10ULL)(ovr_vec, mat_name) != 0u) {
                if (u8* const p2f0 = *reinterpret_cast<u8**>(self + 0x2f0)) {
                    if (u8* const p18 = *reinterpret_cast<u8**>(p2f0 + 0x18)) {
                        need_ex_copy = (*reinterpret_cast<const std::int32_t*>(p18 + 0x10) != 0);
                    }
                }
            }
        }
        if (!need_ex_copy) {
            const float* const f4 = (self[0x0a] != 0u) ? find_by_id(ovr_vec, mat_name, 4u) : nullptr;
            const float* f5 = nullptr;
            if (self[0x12] != 0u) {
                f5 = find_by_id(ovr_vec, mat_name, 5u);
                if (f5 == nullptr) {
                    f5 = find_by_hash(ovr_vec, mat_name, GuestPtr<const void>(0x48ac750ULL));
                }
            }
            const float* const f6 = (self[0x14] != 0u) ? find_by_id(ovr_vec, mat_name, 6u) : nullptr;
            if (f4 == nullptr && f5 == nullptr && f6 == nullptr) {
                bind_cb(self, mat_cb, self);
                return;
            }
            alignas(16) u8 local[0x2e0];
            std::memcpy(local, self, 0x2e0u);
            if (f4 != nullptr) {
                float cur = *reinterpret_cast<const float*>(local + 0x28);
                *reinterpret_cast<float*>(local + 0x28) = cur + (f4[0] - cur) * f4[5];
            }
            if (f5 != nullptr) {
                const __m128 src = _mm_loadu_ps(f5);
                const __m128 w = _mm_set1_ps(f5[5]);
                const __m128 cur = _mm_load_ps(reinterpret_cast<const float*>(local + 0x270));
                _mm_store_ps(reinterpret_cast<float*>(local + 0x270),
                             _mm_add_ps(cur, _mm_mul_ps(_mm_sub_ps(src, cur), w)));
            }
            if (f6 != nullptr) {
                float cur = *reinterpret_cast<const float*>(local + 0x24);
                *reinterpret_cast<float*>(local + 0x24) = cur + (f6[0] - cur) * f6[5];
            }
            bind_cb(self, mat_cb, local);
            return;
        }
    }

    alignas(16) u8 local[0x2e0];
    std::memcpy(local, self, 0x280u);
    using CopyVecFn = void(PS4_SYSV_ABI*)(void*, const void*);
    ResolveFn<CopyVecFn>(0x294c5a0ULL)(local + 0x280, self + 0x280);
    ResolveFn<CopyVecFn>(0x294c450ULL)(local + 0x2a8, self + 0x2a8);
    std::memcpy(local + 0x2d0, self + 0x2d0, 0x10u);

    if (local[0x15] != 0u) {
        using ApplyExFn = void(PS4_SYSV_ABI*)(void*, void*, void*, const void*, void*);
        ResolveFn<ApplyExFn>(0x0edd980ULL)(self, nullptr, ovr_set, mat_name, local);
    }
    if (local[0x0a] != 0u) {
        if (const float* const f4 = find_by_id(ovr_vec, mat_name, 4u)) {
            const float cur = *reinterpret_cast<const float*>(local + 0x28);
            *reinterpret_cast<float*>(local + 0x28) = cur + (f4[0] - cur) * f4[5];
        }
    }
    if (local[0x12] != 0u) {
        const float* f5 = find_by_id(ovr_vec, mat_name, 5u);
        if (f5 == nullptr) {
            f5 = find_by_hash(ovr_vec, mat_name, GuestPtr<const void>(0x48ac750ULL));
        }
        if (f5 != nullptr) {
            const __m128 src = _mm_loadu_ps(f5);
            const __m128 w = _mm_set1_ps(f5[5]);
            const __m128 cur = _mm_load_ps(reinterpret_cast<const float*>(local + 0x270));
            _mm_store_ps(reinterpret_cast<float*>(local + 0x270),
                         _mm_add_ps(cur, _mm_mul_ps(_mm_sub_ps(src, cur), w)));
        }
    }
    if (local[0x14] != 0u) {
        if (const float* const f6 = find_by_id(ovr_vec, mat_name, 6u)) {
            const float cur = *reinterpret_cast<const float*>(local + 0x24);
            *reinterpret_cast<float*>(local + 0x24) = cur + (f6[0] - cur) * f6[5];
        }
    }

    bind_cb(self, mat_cb, local);

    using AllocFreeFn = void(PS4_SYSV_ABI*)(void*, void*);
    if (void* const p2 = *reinterpret_cast<void**>(local + 0x2b0)) {
        void* const alloc2 = *reinterpret_cast<void**>(local + 0x2c8);
        auto* vt2 = *reinterpret_cast<void** const*>(alloc2);
        reinterpret_cast<AllocFreeFn>(vt2[0x70 / 8])(alloc2, p2);
        *reinterpret_cast<std::uint64_t*>(local + 0x2b0) = 0ULL;
        *reinterpret_cast<std::uint64_t*>(local + 0x2b8) = 0ULL;
        *reinterpret_cast<std::uint64_t*>(local + 0x2c0) = 0ULL;
    }
    if (void* const p1 = *reinterpret_cast<void**>(local + 0x288)) {
        void* const alloc1 = *reinterpret_cast<void**>(local + 0x2a0);
        auto* vt1 = *reinterpret_cast<void** const*>(alloc1);
        reinterpret_cast<AllocFreeFn>(vt1[0x70 / 8])(alloc1, p1);
        *reinterpret_cast<std::uint64_t*>(local + 0x288) = 0ULL;
        *reinterpret_cast<std::uint64_t*>(local + 0x290) = 0ULL;
        *reinterpret_cast<std::uint64_t*>(local + 0x298) = 0ULL;
    }
}

// [49] 0x01d6f9d0 (1,805 B) — MapModelObj_EmitToPass (`item@0x1d6f9d0`, 440 calls/f)
// Single-instruction vsqrtss radius + eliminated redundant matrix stack copies +
// 1/8-sampled Cmd294XRay attribution of inner 0x224df10 submission cost.
void PS4_SYSV_ABI GameEngine_MapModelObj_EmitToPass(u8* self, u8* pass_ctx,
                                                    u8* draw_item_ctx) noexcept {
    u8* const r8_50 = *reinterpret_cast<u8**>(self + 0x50);
    u8* const aabb_holder = *reinterpret_cast<u8**>(self + 0x478);
    u8* const r9_a0 = aabb_holder + 0xa0;

    alignas(16) u8 emit_params[0xb0];
    *reinterpret_cast<std::int32_t*>(emit_params + 0x00) = -1;
    *reinterpret_cast<std::uint32_t*>(emit_params + 0x04) = 0u;
    emit_params[0x08] = 1u;
    emit_params[0x09] = (*reinterpret_cast<const std::uint32_t*>(self + 0x4e8) != 0u) ? 1u : 0u;
    _mm_store_ps(reinterpret_cast<float*>(emit_params + 0x10), _mm_setzero_ps());
    *reinterpret_cast<std::uint64_t*>(emit_params + 0x20) = 0ULL;
    _mm_store_ps(reinterpret_cast<float*>(emit_params + 0x90), _mm_setzero_ps());
    *reinterpret_cast<std::uint64_t*>(emit_params + 0xa0) = 0ULL;

    const u8* const xform_tbl =
        *reinterpret_cast<const u8* const*>(*reinterpret_cast<const u8* const*>(self + 0x460) + 0x60);
    const std::size_t xform_idx = *reinterpret_cast<const std::uint32_t*>(self + 0x4ec);
    const float* const xform = reinterpret_cast<const float*>(xform_tbl + xform_idx * 48u);

    alignas(16) __m128 sphere_and_mat[5];
    {
        const __m128 r0 = _mm_load_ps(xform + 0);
        const __m128 r1 = _mm_load_ps(xform + 4);
        const __m128 r2 = _mm_load_ps(xform + 8);
        const __m128 r3 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
        const __m128 lo01 = _mm_movelh_ps(r0, r1);
        const __m128 hi01 = _mm_movehl_ps(r1, r0);
        const __m128 lo23 = _mm_movelh_ps(r2, r3);
        const __m128 hi23 = _mm_movehl_ps(r3, r2);
        sphere_and_mat[1] = _mm_shuffle_ps(lo01, lo23, 0x88);
        sphere_and_mat[2] = _mm_shuffle_ps(lo01, lo23, 0xdd);
        sphere_and_mat[3] = _mm_shuffle_ps(hi01, hi23, 0x88);
        sphere_and_mat[4] = _mm_shuffle_ps(hi01, hi23, 0xdd);
    }

    const __m128 aabb_min = _mm_load_ps(reinterpret_cast<const float*>(aabb_holder + 0x80));
    const __m128 aabb_max = _mm_load_ps(reinterpret_cast<const float*>(aabb_holder + 0x90));
    const __m128 one_w = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    const __m128 aabb_min_w1 =
        _mm_shuffle_ps(aabb_min, _mm_shuffle_ps(aabb_min, one_w, 0xc8), 0xd4);
    const __m128 aabb_max_w1 =
        _mm_shuffle_ps(aabb_max, _mm_shuffle_ps(aabb_max, one_w, 0xc8), 0xd4);

    float radius = 0.0f;
    if (*reinterpret_cast<const std::uint32_t*>(self + 0x4e4) != 0u) {
        sphere_and_mat[0] = _mm_load_ps(reinterpret_cast<const float*>(self + 0x4d0));
        radius = *reinterpret_cast<const float*>(self + 0x4e0);
    } else {
        const __m128 half = _mm_set1_ps(0.5f);
        sphere_and_mat[0] = _mm_mul_ps(_mm_add_ps(aabb_min, aabb_max), half);
        const __m128 ext = _mm_mul_ps(_mm_sub_ps(aabb_max, aabb_min), half);
        const __m128 sq = _mm_mul_ps(ext, ext);
        const __m128 sum = _mm_add_ss(
            _mm_add_ss(sq, _mm_shuffle_ps(sq, sq, 0x55)), _mm_shuffle_ps(sq, sq, 0xaa));
        const float len2 = _mm_cvtss_f32(sum);
        radius = (len2 > 0.0f) ? _mm_cvtss_f32(_mm_sqrt_ss(sum)) : 0.0f;
    }

    const u8 f210 = draw_item_ctx[0x210];
    const u8 b_da = (f210 >> 3u) & 1u;
    emit_params[0x06] = b_da;
    emit_params[0x07] = (f210 >> 4u) & 1u;
    emit_params[0x09] = 1u;
    *reinterpret_cast<void**>(emit_params + 0x90) = self + 0x60;

    const std::int32_t lod_raw =
        *GuestPtr<const std::int32_t>(0x5587d20ULL) +
        *reinterpret_cast<const std::int32_t*>(
            *reinterpret_cast<const u8* const*>(draw_item_ctx + 0x208));
    const std::int32_t lod = (lod_raw < 0) ? 0 : ((lod_raw > 2) ? 2 : lod_raw);
    *reinterpret_cast<std::int32_t*>(emit_params + 0x00) = lod;

    if ((self[0x458] & 2u) != 0u) {
        *reinterpret_cast<void**>(emit_params + 0xa0) =
            (static_cast<std::uint32_t>(lod) <= 1u)
                ? *reinterpret_cast<void**>(r8_50 + 0x380)
                : *reinterpret_cast<void**>(r8_50 + 0x378);
    }
    if (u8* const p480 = *reinterpret_cast<u8**>(self + 0x480)) {
        *reinterpret_cast<void**>(emit_params + 0x98) = *reinterpret_cast<void**>(p480 + 0x50);
    }

    u8 flag_bit0 = 0u;
    if (u8* const p490 = *reinterpret_cast<u8**>(self + 0x490)) {
        const u8 top2 = f210 >> 6u;
        const bool enable = (top2 == 0u) ? (((f210 >> 5u) & 1u) != 0u) : (top2 == 2u);
        if (enable) {
            u8 ok = 0u;
            if (void* const p40 = *reinterpret_cast<void**>(p490 + 0x40)) {
                *reinterpret_cast<void**>(emit_params + 0x20) = p40;
                auto transpose3x4 = [](const float* src, float* dst) noexcept {
                    const __m128 m0 = _mm_load_ps(src + 0);
                    const __m128 m1 = _mm_load_ps(src + 4);
                    const __m128 m2 = _mm_load_ps(src + 8);
                    const __m128 m3 = _mm_load_ps(src + 12);
                    const __m128 lo01 = _mm_movelh_ps(m0, m1);
                    const __m128 hi01 = _mm_movehl_ps(m1, m0);
                    const __m128 lo23 = _mm_movelh_ps(m2, m3);
                    const __m128 hi23 = _mm_movehl_ps(m3, m2);
                    _mm_store_ps(dst + 0, _mm_shuffle_ps(lo01, lo23, 0x88));
                    _mm_store_ps(dst + 4, _mm_shuffle_ps(lo01, lo23, 0xdd));
                    _mm_store_ps(dst + 8, _mm_shuffle_ps(hi01, hi23, 0x88));
                };
                transpose3x4(reinterpret_cast<const float*>(p490 + 0x50),
                             reinterpret_cast<float*>(emit_params + 0x30));
                transpose3x4(reinterpret_cast<const float*>(p490 + 0x90),
                             reinterpret_cast<float*>(emit_params + 0x60));
                ok = 1u;
            }
            flag_bit0 = (ok != 0u && p490[0x4b] == 0u) ? 1u : 0u;
        }
    }
    draw_item_ctx[0x144] = static_cast<u8>((draw_item_ctx[0x144] & 0xfeu) | flag_bit0);

    if (void* const p498 = *reinterpret_cast<void**>(self + 0x498)) {
        *reinterpret_cast<void**>(emit_params + 0x20) = p498;
    }
    if (u8* const p4b0 = *reinterpret_cast<u8**>(self + 0x4b0)) {
        if (p4b0[0x91] != 0u) {
            *reinterpret_cast<void**>(emit_params + 0xa0) = *reinterpret_cast<void**>(p4b0 + 0x30);
        }
    }
    std::memcpy(draw_item_ctx + 0xe0, self + 0x4c0, 0x10u);

    if (*reinterpret_cast<const std::uint64_t*>(self + 0x4a0) != 0xFFFFFFFFFFFFFFFFULL) {
        alignas(16) u8 tmp700[0x620];
        using Ctor700Fn = void(PS4_SYSV_ABI*)(void*);
        using Fill700Fn = void(PS4_SYSV_ABI*)(void*, void*);
        using Apply700Fn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<Ctor700Fn>(0x1d26da0ULL)(tmp700);
        ResolveFn<Fill700Fn>(0x2313870ULL)(self + 0x4a0, tmp700);
        auto* vt = *reinterpret_cast<void** const*>(tmp700);
        reinterpret_cast<Apply700Fn>(vt[0])(tmp700, self + 0x250);
        self[0x410] = 1u;
    }

    // Dinkumware RB-tree in-order walk over optional attached modifiers at self+0x20.
    u8* const tree_head = *reinterpret_cast<u8**>(self + 0x20);
    u8* tree_node = *reinterpret_cast<u8**>(tree_head);
    if (tree_node != tree_head) {
        using ModApplyFn = void(PS4_SYSV_ABI*)(void*, void*);
        do {
            if (u8* const list_wrap = *reinterpret_cast<u8**>(tree_node + 0x58)) {
                u8* const lhead = *reinterpret_cast<u8**>(list_wrap + 0x08);
                for (u8* ln = *reinterpret_cast<u8**>(lhead); ln != lhead;
                     ln = *reinterpret_cast<u8**>(ln)) {
                    void* const mod = *reinterpret_cast<void**>(ln + 0x10);
                    auto* mvt = *reinterpret_cast<void** const*>(mod);
                    reinterpret_cast<ModApplyFn>(mvt[0x18 / 8])(mod, emit_params);
                }
            }
            if (tree_node[0x19] == 0u) {
                u8* right = *reinterpret_cast<u8**>(tree_node + 0x10);
                if (right[0x19] == 0u) {
                    u8* cur = right;
                    for (u8* left = *reinterpret_cast<u8**>(cur); left[0x19] == 0u;
                         left = *reinterpret_cast<u8**>(cur)) {
                        cur = left;
                    }
                    tree_node = cur;
                } else {
                    u8* parent = *reinterpret_cast<u8**>(tree_node + 0x08);
                    while (parent[0x19] == 0u && tree_node == *reinterpret_cast<u8**>(parent + 0x10)) {
                        tree_node = parent;
                        parent = *reinterpret_cast<u8**>(tree_node + 0x08);
                    }
                    tree_node = parent;
                }
            }
        } while (tree_node != tree_head);
    }

    alignas(4) u8 flags2[2] = {2u, b_da};
    const std::uint32_t pass_id = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114);
    if (pass_id == 0x3eu) {
        if (r8_50[0x250] != 0u) {
            const __m128 center_w1 =
                _mm_mul_ps(_mm_add_ps(aabb_min_w1, aabb_max_w1), _mm_set1_ps(0.5f));
            const __m128 mask_xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
            const __m128 p_xyz1 = _mm_add_ps(_mm_and_ps(center_w1, mask_xyz), one_w);
            const __m128 dot_p = _mm_mul_ps(
                p_xyz1, _mm_load_ps(reinterpret_cast<const float*>(pass_ctx + 0x240)));
            const __m128 h1 = _mm_hadd_ps(dot_p, dot_p);
            const float dist = _mm_cvtss_f32(_mm_hadd_ps(h1, h1));
            pass_ctx[0x821] = 1u;
            if (*reinterpret_cast<const float*>(pass_ctx + 0x824) > dist) {
                const __m128 col1 = sphere_and_mat[2];
                const __m128 pd = _mm_mul_ps(col1, center_w1);
                const __m128 ph1 = _mm_hadd_ps(pd, pd);
                const __m128 neg_d = _mm_sub_ps(_mm_setzero_ps(), _mm_hadd_ps(ph1, ph1));
                const __m128 plane =
                    _mm_shuffle_ps(col1, _mm_shuffle_ps(col1, neg_d, 0xc8), 0xd4);
                *reinterpret_cast<float*>(pass_ctx + 0x824) = dist;
                _mm_store_ps(reinterpret_cast<float*>(pass_ctx + 0x830), plane);
            }
            flags2[0] = 0x24u;
        }
        if (r8_50[0x251] != 0u) {
            pass_ctx[0x822] = 1u;
        }
        if (r8_50[0x253] != 0u) {
            pass_ctx[0x820] = 1u;
        }
        if (u8* const p50 = *reinterpret_cast<u8**>(emit_params + 0x90)) {
            if (p50[0x3c2] != 0u) {
                u8* const gx = *GuestPtr<u8*>(0x5540dd8ULL);
                using Sub221c2f0Fn = void(PS4_SYSV_ABI*)(void*, void*, const void*, void*);
                ResolveFn<Sub221c2f0Fn>(0x221c2f0ULL)(gx + 0x5860, r8_50, &sphere_and_mat[1], r9_a0);
            }
        }
    } else if (pass_id >= 1u && pass_id <= 0x35u) {
        if (r8_50[0x250] != 0u) {
            flags2[0] = 0x24u;
        }
    }

    const bool sample =
        NativeOptActive() && Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(self) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);
    const std::uint64_t t0 = sample ? __rdtsc() : 0ULL;
    static const int kIdxModelDrawFilter = BbGameEngine::FindEntryIndexByVma(0x0224df10ULL);
    if (NativeOptActive() && kIdxModelDrawFilter >= 0 &&
        BbGameEngine::IsEntryActive(static_cast<std::size_t>(kIdxModelDrawFilter))) {
        GameEngine_ModelDraw_FilterAndDispatch(self, pass_ctx, flags2, draw_item_ctx + 0xa0,
                                               draw_item_ctx,
                                               reinterpret_cast<const float*>(sphere_and_mat),
                                               radius, emit_params, r8_50, r9_a0);
    } else {
        using Emit224df10Fn =
            void(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, void*, float, void*, void*, void*);
        ResolveFn<Emit224df10Fn>(0x224df10ULL)(self, pass_ctx, flags2, draw_item_ctx + 0xa0,
                                               draw_item_ctx, sphere_and_mat, radius, emit_params,
                                               r8_50, r9_a0);
    }
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x224df10ULL, t1 - t0);
    }
}

} // extern "C"

namespace {

alignas(16) const std::array<std::uint32_t, 0x168u / 4u> kSingleModelDrawParamDefaults = []() {
    std::array<std::uint32_t, 0x168u / 4u> d{};
    constexpr std::uint32_t kF1 = 0x3f800000u;     // 1.0f
    constexpr std::uint32_t kFN100 = 0xc2c80000u;  // -100.0f
    constexpr std::uint32_t kFP100 = 0x42c80000u;  // +100.0f
    constexpr std::uint32_t kNeg1 = 0xffffffffu;
    d[0x010 / 4] = kF1;    d[0x014 / 4] = kF1;
    d[0x020 / 4] = kF1;    d[0x024 / 4] = kF1;
    d[0x030 / 4] = kF1;    d[0x034 / 4] = kF1;
    d[0x040 / 4] = kF1;    d[0x044 / 4] = kF1;
    d[0x060 / 4] = kF1;    d[0x064 / 4] = kF1;    d[0x068 / 4] = kF1;    d[0x06c / 4] = kF1;
    d[0x070 / 4] = kNeg1;  d[0x074 / 4] = kNeg1;
    d[0x098 / 4] = kFN100; d[0x09c / 4] = kFN100; d[0x0a0 / 4] = kFN100;
    d[0x0a4 / 4] = kFP100; d[0x0a8 / 4] = kFP100; d[0x0ac / 4] = kFP100;
    d[0x0b0 / 4] = 0x000000ffu;
    d[0x0d4 / 4] = kNeg1;  d[0x0dc / 4] = kNeg1;
    d[0x0e0 / 4] = kNeg1;  d[0x0e4 / 4] = kNeg1;  d[0x0e8 / 4] = kNeg1;  d[0x0ec / 4] = kNeg1;
    d[0x0f0 / 4] = kF1;    d[0x0f4 / 4] = kF1;    d[0x0f8 / 4] = kF1;    d[0x0fc / 4] = kF1;
    d[0x160 / 4] = kF1;    d[0x164 / 4] = kF1;
    return d;
}();

[[gnu::always_inline]] inline void SingleModelQueryBegin(u8* pass_ctx, std::uint32_t qtype,
                                                         void* qobj) noexcept {
    if (qtype == 4u) {
        u8* const gctx = *reinterpret_cast<u8**>(pass_ctx + 0x438);
        using IdFn = u8*(PS4_SYSV_ABI*)(void*);
        using PredSetFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
        using FlushFn = void(PS4_SYSV_ABI*)(void*);
        u8* const desc = ResolveFn<IdFn>(0x26a94c0ULL)(qobj);
        ResolveFn<PredSetFn>(0x1077570ULL)(gctx + 0x10, *reinterpret_cast<void**>(desc + 0x10), 0u,
                                           1u);
        ResolveFn<FlushFn>(0x26af700ULL)(gctx + 0x10);
        *reinterpret_cast<void**>(gctx + 0xbcb8) = qobj;
        gctx[0xbcc0] = 0u;
    } else if (qtype == 3u) {
        using BeginQFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
        ResolveFn<BeginQFn>(0x2169ec0ULL)(*reinterpret_cast<void**>(pass_ctx + 0x438), nullptr,
                                          qobj);
    }
}

[[gnu::always_inline]] inline void SingleModelQueryEnd(u8* pass_ctx, std::uint32_t qtype,
                                                       void* qobj) noexcept {
    if (qtype == 4u) {
        u8* const gctx = *reinterpret_cast<u8**>(pass_ctx + 0x438);
        using PredClrFn = void(PS4_SYSV_ABI*)(void*);
        using FlushFn = void(PS4_SYSV_ABI*)(void*);
        ResolveFn<PredClrFn>(0x1077600ULL)(gctx + 0x10);
        ResolveFn<FlushFn>(0x26af700ULL)(gctx + 0x10);
        *reinterpret_cast<std::uint64_t*>(gctx + 0xbcb8) = 0ULL;
        gctx[0xbcc0] = 0u;
    } else if (qtype == 3u) {
        using EndQFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
        ResolveFn<EndQFn>(0x216a070ULL)(*reinterpret_cast<void**>(pass_ctx + 0x438), nullptr, qobj);
    }
}

[[gnu::always_inline]] inline void SingleModelClearVsSrv32(u8* pass_ctx) noexcept {
    u8* const gfx = *reinterpret_cast<u8**>(pass_ctx + 0x430);
    *reinterpret_cast<std::uint64_t*>(gfx + 0x888) = 0ULL;
    auto& lo = *reinterpret_cast<std::uint32_t*>(gfx + 0x960);
    if (lo > 0x20u) lo = 0x20u;
    auto& hi = *reinterpret_cast<std::uint32_t*>(gfx + 0x964);
    if (hi < 0x21u) hi = 0x21u;
    u8* const gnm = *reinterpret_cast<u8**>(gfx + 0x08);
    *reinterpret_cast<std::uint64_t*>(gnm + 0x1968) |= 0x100000000ULL;
    *reinterpret_cast<std::uint64_t*>(gnm + 0xd228) = 0ULL;
}

} // namespace

extern "C" {

// [50] 0x02250690 (2,272 B) — SingleModelDraw_Op3 (`op3@0x2250690`, 1.08 ms / 117 calls/f)
// Fast constexpr default-param blit + direct GameEngine_ModelDraw_UpdateEnvAndLightingCBs +
// omitted 1-byte `0x0e588a0` no-op + 1/8-sampled Cmd294XRay sub-phase breakdown.
void PS4_SYSV_ABI GameEngine_SingleModelDraw_Op3(u8* self, u8* pass_ctx,
                                                 const u8* cmd_payload) noexcept {
    using InitDrawObjFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*);
    using SetupEnvFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
    using FillInstFn = void(PS4_SYSV_ABI*)(std::uint32_t, void*, void*, void*, void*, void*,
                                           std::uint32_t, void*, void*);
    using UpdateSubFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                            const void*, std::uint32_t, std::uint32_t);
    using FinalizeEnvFn = void(PS4_SYSV_ABI*)(void*);
    using NoopFiniFn = void(PS4_SYSV_ABI*)(void*);
    using DispatchMeshFn = std::uint32_t(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, void**,
                                                        std::uint8_t);

    const bool opt = NativeOptActive();
    alignas(16) u8 draw_obj[0x400];

    u8* const alt = *reinterpret_cast<u8* const*>(cmd_payload + 0x08);
    if (alt != nullptr) {
        if (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Audit) [[unlikely]] {
            const std::uint32_t pass_id = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114);
            const std::int32_t pass_type = *reinterpret_cast<const std::int32_t*>(alt + 0x00);
            if (pass_id == 0x3eu || pass_type == 4 || pass_type == 5) {
                const std::uint64_t sv = self ? *reinterpret_cast<const std::uint64_t*>(self) : 0ULL;
                const std::uint64_t vtbl_rva =
                    (sv >= g_ge_image_base) ? (sv - g_ge_image_base) : sv;
                const u8* mres = *reinterpret_cast<const u8* const*>(alt + 0x178);
                if (mres == nullptr && vtbl_rva == 0x53a2ac0ULL && self != nullptr) {
                    mres = *reinterpret_cast<const u8* const*>(self + 0x50);
                }
                const std::uint64_t dlo = *reinterpret_cast<const std::uint64_t*>(alt + 0xe0);
                const std::uint64_t dhi = *reinterpret_cast<const std::uint64_t*>(alt + 0xe8);
                Vulkan::AuditObservePlaybackDrawGlobal(
                    static_cast<Vulkan::GpuSkinAuditDrawSrc>(1u), mres, vtbl_rva, pass_type, 1u,
                    dlo, dhi);
            }
        }
        void* const p0 = *reinterpret_cast<void* const*>(cmd_payload + 0x00);
        ResolveFn<InitDrawObjFn>(0x224c940ULL)(draw_obj, pass_ctx + 0x720, pass_ctx + 0x440,
                                               alt + 0x10);
        using PrepAltFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*);
        auto* svt = *reinterpret_cast<void** const*>(self);
        reinterpret_cast<PrepAltFn>(svt[0x38 / 8])(self, pass_ctx, draw_obj, alt, p0);

        if (void* const q = *reinterpret_cast<void**>(alt + 0x1a0)) {
            SingleModelQueryBegin(pass_ctx, *reinterpret_cast<const std::uint32_t*>(alt), q);
        }
        ResolveFn<FinalizeEnvFn>(0x224d020ULL)(draw_obj);
        using DrawAltFn = void(PS4_SYSV_ABI*)(void*, void*);
        svt = *reinterpret_cast<void** const*>(self);
        reinterpret_cast<DrawAltFn>(svt[0x40 / 8])(self, draw_obj);
        if (!opt) {
            ResolveFn<NoopFiniFn>(0x0e588a0ULL)(draw_obj);
        }
        if (void* const q = *reinterpret_cast<void**>(alt + 0x1a0)) {
            SingleModelQueryEnd(pass_ctx, *reinterpret_cast<const std::uint32_t*>(alt), q);
        }
        SingleModelClearVsSrv32(pass_ctx);
        return;
    }

    u8* const p0 = *reinterpret_cast<u8* const*>(cmd_payload + 0x00);
    if (p0[0x1a] == 0x0au) {
        return;
    }

    const bool sample =
        opt && Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(p0) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    u8* const item = *reinterpret_cast<u8**>(p0 + 0x68);
    alignas(16) u8 param[0x1b0];
    std::memcpy(param, kSingleModelDrawParamDefaults.data(), 0x168u);

    const std::int32_t pass_type = static_cast<std::int8_t>(p0[0x1a]);
    *reinterpret_cast<std::int32_t*>(param + 0x00) = pass_type;
    *reinterpret_cast<std::uint32_t*>(param + 0x04) = static_cast<std::uint32_t>(p0[0x1b]);
    *reinterpret_cast<std::uint64_t*>(param + 0x168) = 0ULL;
    const std::uint64_t lod_q = *reinterpret_cast<const std::uint64_t*>(p0 + 0x08);
    *reinterpret_cast<std::uint64_t*>(param + 0x170) = lod_q;
    u8* const model_res = *reinterpret_cast<u8**>(p0 + 0x00);
    if (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Audit) [[unlikely]] {
        const std::uint32_t pass_id = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114);
        if (pass_id == 0x3eu || pass_type == 4 || pass_type == 5) {
            const std::uint64_t sv = self ? *reinterpret_cast<const std::uint64_t*>(self) : 0ULL;
            const std::uint64_t vtbl_rva = (sv >= g_ge_image_base) ? (sv - g_ge_image_base) : sv;
            const std::uint64_t dlo =
                item ? *reinterpret_cast<const std::uint64_t*>(item + 0x20) : ~0ULL;
            const std::uint64_t dhi =
                item ? *reinterpret_cast<const std::uint64_t*>(item + 0x28) : ~0ULL;
            Vulkan::AuditObservePlaybackDrawGlobal(
                static_cast<Vulkan::GpuSkinAuditDrawSrc>(0u), model_res, vtbl_rva, pass_type, 1u,
                dlo, dhi);
        }
    }
    *reinterpret_cast<u8**>(param + 0x178) = model_res;
    u8* const p10 = *reinterpret_cast<u8**>(item + 0x10);
    *reinterpret_cast<void**>(param + 0x180) = *reinterpret_cast<void**>(p10 + 0x30);
    void* const p60_item = *reinterpret_cast<void**>(item + 0x60);
    *reinterpret_cast<void**>(param + 0x188) = p60_item;
    *reinterpret_cast<void**>(param + 0x190) = *reinterpret_cast<void**>(item + 0x70);
    *reinterpret_cast<void**>(param + 0x198) = *reinterpret_cast<void**>(p0 + 0x10);
    void* const qobj = *reinterpret_cast<void**>(item + 0x78);
    *reinterpret_cast<void**>(param + 0x1a0) = qobj;
    param[0x1a8] = p0[0x1c];

    std::uint64_t t0 = sample ? __rdtsc() : 0ULL;
    ResolveFn<InitDrawObjFn>(0x224c940ULL)(draw_obj, pass_ctx + 0x720, pass_ctx + 0x440,
                                           *reinterpret_cast<void**>(p0 + 0x60));
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x224c940ULL, t1 - t0);
    }

    *reinterpret_cast<std::uint32_t*>(draw_obj + 0x018) = static_cast<std::uint32_t>(lod_q);
    *reinterpret_cast<void**>(draw_obj + 0x1a0) = p60_item;
    std::memcpy(draw_obj + 0x110, item + 0x80, 0x60u);

    if (sample) t0 = __rdtsc();
    ResolveFn<SetupEnvFn>(0x2251f10ULL)(pass_ctx, draw_obj, param);
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x2251f10ULL, t1 - t0);
    }

    alignas(16) u8 local_cb[0xd0];
    const std::int64_t rem = reinterpret_cast<std::int64_t>(p10) % 100000LL;
    const std::uint32_t seed = static_cast<std::uint32_t>(rem >= 0 ? rem : -rem);
    if (sample) t0 = __rdtsc();
    if (opt) {
        GameEngine_ModelDraw_UpdateEnvAndLightingCBs(0u, p10, pass_ctx, draw_obj, item, param, seed,
                                                     local_cb, nullptr);
    } else {
        ResolveFn<FillInstFn>(0x2253970ULL)(0u, p10, pass_ctx, draw_obj, item, param, seed,
                                            local_cb, nullptr);
    }
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x2253970ULL, t1 - t0);
    }

    u8* const gx_state = *GuestPtr<u8*>(0x5540dd8ULL);
    u8* const cb_table = *reinterpret_cast<u8**>(gx_state + 0x6070);
    u8* const inst_cb = *reinterpret_cast<u8**>(cb_table + 0xed0);

    u8* gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
    *reinterpret_cast<u8**>(gctx + 0x6a0) = inst_cb;
    if (*reinterpret_cast<std::uint32_t*>(gctx + 0x6f0) > 4u) {
        *reinterpret_cast<std::uint32_t*>(gctx + 0x6f0) = 4u;
    }
    if (*reinterpret_cast<std::uint32_t*>(gctx + 0x6f4) < 5u) {
        *reinterpret_cast<std::uint32_t*>(gctx + 0x6f4) = 5u;
    }
    u8* gnm = *reinterpret_cast<u8**>(gctx + 0x08);
    *reinterpret_cast<std::uint64_t*>(gnm + 0x78) |= 0x100000ULL;
    if (inst_cb != nullptr) {
        MarkGnmResourceUsage(inst_cb, 0x10010ULL);
    }
    *reinterpret_cast<u8**>(gnm + 0xc168) = inst_cb;

    gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
    *reinterpret_cast<u8**>(gctx + 0x988) = inst_cb;
    if (*reinterpret_cast<std::uint32_t*>(gctx + 0x9d8) > 4u) {
        *reinterpret_cast<std::uint32_t*>(gctx + 0x9d8) = 4u;
    }
    if (*reinterpret_cast<std::uint32_t*>(gctx + 0x9dc) < 5u) {
        *reinterpret_cast<std::uint32_t*>(gctx + 0x9dc) = 5u;
    }
    gnm = *reinterpret_cast<u8**>(gctx + 0x08);
    *reinterpret_cast<std::uint64_t*>(gnm + 0x1978) |= 0x100000ULL;
    if (inst_cb != nullptr) {
        MarkGnmResourceUsage(inst_cb, 0x100010ULL);
    }
    *reinterpret_cast<u8**>(gnm + 0xd548) = inst_cb;

    gctx = **reinterpret_cast<u8***>(draw_obj + 0x08);
    gnm = *reinterpret_cast<u8**>(gctx + 0x08);
    if (sample) t0 = __rdtsc();
    ResolveFn<UpdateSubFn>(0x2168a20ULL)(gnm, gnm + 0xb730, inst_cb, 0u, 0u, local_cb, 0u, 0u);
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x2168a20ULL, t1 - t0);
    }

    if (qobj != nullptr) {
        SingleModelQueryBegin(pass_ctx, static_cast<std::uint32_t>(pass_type), qobj);
    }

    if (sample) t0 = __rdtsc();
    ResolveFn<FinalizeEnvFn>(0x224d020ULL)(draw_obj);
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x224d020ULL, t1 - t0);
    }

    if (model_res[0x2cc] != 0u) {
        const std::uint32_t max_lod = *reinterpret_cast<const std::uint32_t*>(model_res + 0x204);
        auto& cur_lod = *reinterpret_cast<std::uint32_t*>(draw_obj + 0x018);
        if (max_lod <= cur_lod) {
            cur_lod = max_lod - 1u;
        }
        void* single_item = item;
        if (sample) t0 = __rdtsc();
        ResolveFn<DispatchMeshFn>(0x21cfb30ULL)(model_res, model_res + 0x210, draw_obj, 1u,
                                                &single_item, 0u);
        if (sample) [[unlikely]] {
            const std::uint64_t t1 = __rdtsc();
            if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x21cfb30ULL, t1 - t0);
        }
    }

    if (!opt) {
        ResolveFn<NoopFiniFn>(0x0e588a0ULL)(draw_obj);
    }

    if (qobj != nullptr) {
        SingleModelQueryEnd(pass_ctx, static_cast<std::uint32_t>(pass_type), qobj);
    }
    SingleModelClearVsSrv32(pass_ctx);
}

// ============================================================================
// Batch 14 — RenderPassCtx_ApplyPassState (`0x22d32d0`), CopyBase (`0x0ec8400`),
// ResetStateDirty (`0x225f430`), SfxRendererB_Draw (`0x28baa40`), &
// ShadowCubeFace_BlitAndBlur_Op4 (`0x22b6f00`)
// ============================================================================

// [51] 0x00ec8400 (384 B) — RenderPassCtx_CopyBase
void PS4_SYSV_ABI GameEngine_RenderPassCtx_CopyBase(u8* dst, const u8* src) noexcept {
    using CopyHdrFn = void(PS4_SYSV_ABI*)(void*, const void*);
    ResolveFn<CopyHdrFn>(0x2291530ULL)(dst, src);
    ResolveFn<CopyHdrFn>(0x21935f0ULL)(dst + 0x440, src + 0x440);
    std::memcpy(dst + 0x660, src + 0x660, 0x68u);
    std::memcpy(dst + 0x6cc, src + 0x6cc, 0x18u);
    std::memcpy(dst + 0x6f0, src + 0x6f0, 0x09u);
    std::memcpy(dst + 0x6fc, src + 0x6fc, 0x10u);
    std::memcpy(dst + 0x710, src + 0x710, 0x10u);
}

// [52] 0x0225f430 (520 B) — RenderPassCtx_ResetStateDirty
void PS4_SYSV_ABI GameEngine_RenderPassCtx_ResetStateDirty(u8* dst, const u8* src) noexcept {
    *reinterpret_cast<std::uint64_t*>(dst + 0x28) = *reinterpret_cast<const std::uint64_t*>(src + 0x28);
    *reinterpret_cast<std::uint64_t*>(dst + 0x18) = *reinterpret_cast<const std::uint64_t*>(src + 0x18);
    *reinterpret_cast<std::uint64_t*>(dst + 0x20) = *reinterpret_cast<const std::uint64_t*>(src + 0x20);
    *reinterpret_cast<std::uint64_t*>(dst + 0x30) = 0ULL;

    u8* const cmd = *reinterpret_cast<u8**>(dst + 0x10);
    const std::uint64_t f1670 = *reinterpret_cast<const std::uint64_t*>(cmd + 0x1670) | 0xFFFFFFFDULL;
    *reinterpret_cast<std::uint64_t*>(cmd + 0x1670) = f1670;
    *reinterpret_cast<std::uint64_t*>(cmd + 0x1688) = 0x0000000800000000ULL;

    // Reset dirty bitmasks across all 6 shader stages (0x1690..0x1728: 19 qwords = 152 B -> -1).
    std::memset(cmd + 0x1690, 0xFF, 0x98u);

    constexpr std::uint64_t kSrvRange = 0x0000003B00000000ULL; // [0, 0x3b]
    constexpr std::uint64_t kCbRange = 0x0000000E00000000ULL;  // [0, 0x0e]
    constexpr std::uint64_t kSmpRange = 0x0000001000000000ULL; // [0, 0x10]

    // Stage 0 (VS), 1 (PS), 2 (GS), 3 (HS), 4 (DS), 5 (CS) — stride 0x2e8 bytes!
    for (std::size_t s = 0; s < 6u; ++s) {
        const std::size_t base = 0x678u + s * 0x2e8u;
        *reinterpret_cast<std::uint64_t*>(cmd + base + 0x000u) = kSrvRange;
        *reinterpret_cast<std::uint64_t*>(cmd + base + 0x078u) = kCbRange;
        *reinterpret_cast<std::uint64_t*>(cmd + base + 0x100u) = kSmpRange;
    }

    if (NativeOptActive()) {
        // dst[0x30] was just cleared to 0 above, so 0x225f390 skips both flag bits and calls 0x219fcf0(cmd).
        using FlushDirtyFn = void(PS4_SYSV_ABI*)(void*);
        ResolveFn<FlushDirtyFn>(0x219fcf0ULL)(cmd);
    } else {
        using TailFn = void(PS4_SYSV_ABI*)(void*);
        ResolveFn<TailFn>(0x225f390ULL)(dst);
    }
}

// [53] 0x022d32d0 (3,187 B) — RenderPassCtx_ApplyPassState (`pass@0x22d32d0`, 0.42..0.60 ms / 84..97c)
// Compacts 650+ scattered scalar/16-byte stores into contiguous AVX2 memcpys preserving every
// untouched field (notably `dst+0x15b8`), devirtualizes `0x0ec8400` and `0x225f430`, and adds
// 1/8-sampled sub-phase X-Ray inside Cmd294XRay.
void PS4_SYSV_ABI GameEngine_RenderPassCtx_ApplyPassState(u8* dst, const u8* src) noexcept {
    const bool opt = NativeOptActive();
    const bool sample =
        opt && Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(src) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    std::uint64_t t0 = sample ? __rdtsc() : 0ULL;
    if (opt) {
        GameEngine_RenderPassCtx_CopyBase(dst, src);
    } else {
        using CopyBaseFn = void(PS4_SYSV_ABI*)(void*, const void*);
        ResolveFn<CopyBaseFn>(0x0ec8400ULL)(dst, src);
    }
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x0ec8400ULL, t1 - t0);
    }

    u8* const cmd = *reinterpret_cast<u8**>(dst + 0x430);
    // Contiguous merge of [src+0x1aa8..0x3108) (0x1660 B) and [src+0x3108..0x31c0) (0xb8 B).
    std::memcpy(cmd + 0x10, src + 0x1aa8, 0x1718u);

    if (sample) t0 = __rdtsc();
    if (opt) {
        GameEngine_RenderPassCtx_ResetStateDirty(dst + 0x720, src + 0x720);
    } else {
        using ResetFn = void(PS4_SYSV_ABI*)(void*, const void*);
        ResolveFn<ResetFn>(0x225f430ULL)(dst + 0x720, src + 0x720);
    }
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x225f430ULL, t1 - t0);
    }

    // Exact 13 contiguous byte ranges copied by 0x22d3332..0x22d3e7d (preserving all holes, e.g. +0x15b8).
    std::memcpy(dst + 0x10c0, src + 0x10c0, 0x068u);
    std::memcpy(dst + 0x112c, src + 0x112c, 0x018u);
    std::memcpy(dst + 0x1150, src + 0x1150, 0x068u);
    std::memcpy(dst + 0x11bc, src + 0x11bc, 0x018u);
    std::memcpy(dst + 0x11f0, src + 0x11f0, 0x144u);
    std::memcpy(dst + 0x1340, src + 0x1340, 0x148u);
    std::memcpy(dst + 0x148c, src + 0x148c, 0x018u);
    std::memcpy(dst + 0x14b0, src + 0x14b0, 0x104u);
    dst[0x15c0] = src[0x15c0];
    *reinterpret_cast<std::uint32_t*>(dst + 0x15c4) =
        *reinterpret_cast<const std::uint32_t*>(src + 0x15c4);
    std::memcpy(dst + 0x15d0, src + 0x15d0, 0x414u);
    std::memcpy(dst + 0x19f0, src + 0x19f0, 0x098u);
    std::memcpy(dst + 0x1a90, src + 0x1a90, 0x018u);

    u8* const gx_state = *GuestPtr<u8*>(0x5540dd8ULL);
    u8* const cb_table = *reinterpret_cast<u8**>(gx_state + 0x6070);
    u8* const gnm = *reinterpret_cast<u8**>(dst + 0x438);
    using UpdateSubFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                            const void*, std::uint32_t, std::uint32_t);
    const auto update_sub = ResolveFn<UpdateSubFn>(0x2168a20ULL);

    if (sample) t0 = __rdtsc();
    update_sub(gnm, gnm + 0xb730, *reinterpret_cast<void**>(cb_table + 0x288), 0u, 0u, dst + 0x15d0,
               0u, 0u);
    update_sub(gnm, gnm + 0xb730, *reinterpret_cast<void**>(cb_table + 0x2b8), 0u, 0u, dst + 0x1930,
               0u, 0u);
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x22d3001ULL, t1 - t0);
    }

    if (void* const obj = *reinterpret_cast<void**>(dst + 0x15b8)) {
        using HookCbFn = void(PS4_SYSV_ABI*)(void*, std::uint64_t);
        auto* vt = *reinterpret_cast<void** const*>(obj);
        reinterpret_cast<HookCbFn>(vt[0x18 / 8])(
            obj, *reinterpret_cast<const std::uint64_t*>(dst + 0x1a80));
        void* const obj2 = *reinterpret_cast<void**>(dst + 0x15b8);
        auto* vt2 = *reinterpret_cast<void** const*>(obj2);
        reinterpret_cast<HookCbFn>(vt2[0x20 / 8])(
            obj2, *reinterpret_cast<const std::uint64_t*>(dst + 0x1aa0));
    }
}

// [54] 0x028baa40 (200 B) — SfxRendererB_Draw (`sfx@0x28baa40`, 0.09..0.15 ms / 31c)
void PS4_SYSV_ABI GameEngine_SfxRendererB_Draw(u8* self, u8* sfx_ctx, u8* draw_item) noexcept {
    u8* const sub = *reinterpret_cast<u8**>(self + 0x10);
    if (sub == nullptr) {
        return;
    }
    if (*reinterpret_cast<const std::uint32_t*>(sfx_ctx + 0x18) !=
        *reinterpret_cast<const std::uint32_t*>(self + 0x18)) {
        *reinterpret_cast<void**>(sfx_ctx + 0x08) = self;
        using EvalParamsFn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<EvalParamsFn>(0x28bd160ULL)(*reinterpret_cast<void**>(self + 0x10), sfx_ctx);
        return;
    }
    if (draw_item == nullptr) {
        return;
    }
    const std::uint32_t mode = *reinterpret_cast<const std::uint32_t*>(draw_item + 0x00);
    u8* const payload = draw_item + 0x10;
    if (mode == 3u) {
        void* const p0 = *reinterpret_cast<void**>(payload);
        if (p0 == nullptr) return;
        void* const p1 = *reinterpret_cast<void**>(draw_item + 0x18);
        if (p1 == nullptr) return;
        float f20 = *reinterpret_cast<const float*>(draw_item + 0x20);
        const std::uint32_t b28 = draw_item[0x28];
        using Mode3Fn = std::uint8_t(PS4_SYSV_ABI*)(void*, void*, void*, float*, std::uint32_t);
        if (ResolveFn<Mode3Fn>(0x28bcce0ULL)(sub, p0, p1, &f20, b28) != 0u) {
            *reinterpret_cast<std::uint32_t*>(self + 0x08) =
                *reinterpret_cast<const std::uint32_t*>(draw_item + 0x24);
        }
    } else if (mode == 2u) {
        using Mode2Fn = void(PS4_SYSV_ABI*)(void*, void*);
        ResolveFn<Mode2Fn>(0x28bd2a0ULL)(sub, payload);
    } else if (mode == 0u) {
        if (NativeOptActive()) {
            GameEngine_SfxGxRecord_Update(sub, payload);
        } else {
            using Mode0Fn = void(PS4_SYSV_ABI*)(void*, void*);
            ResolveFn<Mode0Fn>(0x28bcf50ULL)(sub, payload);
        }
    } else {
        using ModeOtherFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, void*);
        ResolveFn<ModeOtherFn>(0x28bd130ULL)(sub, mode, payload);
    }
}

// [55] 0x022b6f00 (532 B) — ShadowCubeFace_BlitAndBlur_Op4 (`op4@0x22b6f00`, 0.10 ms / 19c)
void PS4_SYSV_ABI GameEngine_ShadowCubeFace_BlitAndBlur_Op4(u8* pass_ctx, u8* cube_desc,
                                                            std::uint32_t face_idx) noexcept {
    u8* const gx_state = *GuestPtr<u8*>(0x5540dd8ULL);
    u8* const blur_mgr = *reinterpret_cast<u8**>(gx_state + 0x6078);

    const std::uint32_t dim = *reinterpret_cast<const std::uint32_t*>(cube_desc + 0x50);
    alignas(8) std::uint32_t rt_desc[7]{dim, dim, 0x22u, 1u, 1u, 0u, 0u};

    using AllocRtFn = u8*(PS4_SYSV_ABI*)(void*, const void*);
    u8* const tmp_rt = ResolveFn<AllocRtFn>(0x22752b0ULL)(blur_mgr, rt_desc);
    if (tmp_rt == nullptr) {
        return;
    }

    const bool sample =
        NativeOptActive() && Cmd294XRayEnabled() &&
        (((face_idx ^ g_cmd294_seed.load(std::memory_order_relaxed)) & 7u) == 0u);

    u8* const cmd_ctx = *reinterpret_cast<u8**>(pass_ctx + 0x430);
    u8* const gnm = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
    void* const dst_tex = *reinterpret_cast<void**>(tmp_rt + 0x40);
    u8* const src_wrap = *reinterpret_cast<u8**>(cube_desc + 0x30);
    void* const src_tex = *reinterpret_cast<void**>(src_wrap + 0x08);

    std::uint64_t t0 = sample ? __rdtsc() : 0ULL;
    using CopySubresFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t,
                                             std::uint32_t, std::uint32_t, void*, std::uint32_t,
                                             void*);
    ResolveFn<CopySubresFn>(0x2168880ULL)(gnm, nullptr, dst_tex, 0u, 0u, 0u, 0u, src_tex, face_idx,
                                          nullptr);
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x2168880ULL, t1 - t0);
    }

    if (sample) t0 = __rdtsc();
    using BlurFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t, std::uint32_t, void*,
                                       float, void*, std::uint32_t, std::uint32_t, std::uint32_t);
    ResolveFn<BlurFn>(0x22740d0ULL)(blur_mgr, pass_ctx + 0x440, *reinterpret_cast<void**>(tmp_rt + 0x48),
                                    0u, 0u, src_wrap, 3.2f, nullptr, 1u, 0u, 0u);
    if (sample) [[unlikely]] {
        const std::uint64_t t1 = __rdtsc();
        if (t1 >= t0) RecordCmd294Sample((0x05ULL << 56u) | 0x22740d0ULL, t1 - t0);
    }

    u8* const cur_worker = *GuestTlsSlot<u8*>(0x53e4658ULL);
    const std::uint32_t worker_bit = 1u << cur_worker[0xa0];

    void* const mtx = blur_mgr + 0xad0;
    auto* mvt = *reinterpret_cast<void** const*>(mtx);
    using LockFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t);
    using UnlockFn = void(PS4_SYSV_ABI*)(void*);
    reinterpret_cast<LockFn>(mvt[0x18 / 8])(mtx, 0xFFFFFFFFu);

    u8** cur = *reinterpret_cast<u8***>(blur_mgr + 0xa98);
    u8** const end = *reinterpret_cast<u8***>(blur_mgr + 0xaa0);
    for (; cur != end; ++cur) {
        u8* const entry = *cur;
        if (entry + 0x20 == tmp_rt) {
            *reinterpret_cast<std::uint32_t*>(entry + 0x1c) &= ~worker_bit;
            break;
        }
    }
    mvt = *reinterpret_cast<void** const*>(mtx);
    reinterpret_cast<UnlockFn>(mvt[0x28 / 8])(mtx);

    u8* const cmd2 = *reinterpret_cast<u8**>(pass_ctx + 0x430);
    u8* const gnm2 = *reinterpret_cast<u8**>(cmd2 + 0x08);
    u8* const def_st =
        *reinterpret_cast<u8**>(*GuestPtr<u8*>(0x55406c8ULL) + 0x250);
    void* const def_blend = *reinterpret_cast<void**>(def_st + 0x1d0);
    *reinterpret_cast<void**>(cmd2 + 0x210) = def_blend;
    cmd2[0x218] = 0xFFu;
    *reinterpret_cast<void**>(gnm2 + 0xbc08) = def_blend;
    gnm2[0xbcb4] = 0xFFu;

    void* const def_ds = *reinterpret_cast<void**>(def_st + 0x208);
    *reinterpret_cast<void**>(cmd2 + 0x258) = def_ds;
    *reinterpret_cast<void**>(gnm2 + 0xb970) = def_ds;

    using RestoreFn = void(PS4_SYSV_ABI*)(void*, void*);
    ResolveFn<RestoreFn>(0x22b01a0ULL)(nullptr, cmd2);
}

// ============================================================================
// Batch 15 — GXMaterialCB_UploadAndBind (`0x00e4b0c0`, 2,382 calls/f) &
// Material_BindShaderProgram (`0x0292f510`, 1,191 calls/f)
// ============================================================================

// [56] 0x00e4b0c0 (407 B) — GXMaterialCB_UploadAndBind
// Inlines `0x217f840` (GXStructuredBuffer_UploadDataToContext) and VS/PS/GS CB dirty-mask
// + `MarkGnmResourceUsage` (`0x2168d90` / `0x2169370` / `0x2168ff0`), eliminating 2-3
// trampoline calls on every material bind (~2,382x/frame).
void PS4_SYSV_ABI GameEngine_GXMaterialCB_UploadAndBind(u8* self, u8* cmd_ctx,
                                                        std::uint32_t vs_slot,
                                                        std::uint32_t ps_slot,
                                                        std::uint32_t gs_slot) noexcept {
    void* const src_data = *reinterpret_cast<void**>(self + 0x08);
    if (src_data == nullptr || ps_slot > 0x0du) {
        return;
    }

    u8* const buf_wrap = *reinterpret_cast<u8**>(self + 0x10);
    const bool opt = NativeOptActive();
    if (opt) {
        if (u8* const cb_res = *reinterpret_cast<u8**>(buf_wrap + 0x00)) {
            u8* const gnm = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
            using UpdateSubFn = void(PS4_SYSV_ABI*)(void*, void*, void*, std::uint32_t,
                                                    std::uint32_t, const void*, std::uint32_t,
                                                    std::uint32_t);
            ResolveFn<UpdateSubFn>(0x2168a20ULL)(gnm, gnm + 0xb730, cb_res, 0u, 0u, src_data, 0u,
                                                 0u);
        }
    } else {
        using UploadBufFn = void(PS4_SYSV_ABI*)(void*, void*, const void*);
        ResolveFn<UploadBufFn>(0x217f840ULL)(buf_wrap, cmd_ctx, src_data);
    }

    auto bind_cb_stage = [opt, cmd_ctx](u8* cb_res, std::uint32_t slot, std::size_t ctx_arr_off,
                                        std::size_t ctx_lo_off, std::size_t ctx_hi_off,
                                        std::size_t gnm_dirty_off, std::size_t gnm_arr_off,
                                        std::uint64_t usage_stage_bit,
                                        std::uint64_t fallback_vma, void* wrap_ptr) noexcept {
        *reinterpret_cast<u8**>(cmd_ctx + ctx_arr_off + static_cast<std::size_t>(slot) * 8u) =
            cb_res;
        auto& lo = *reinterpret_cast<std::uint32_t*>(cmd_ctx + ctx_lo_off);
        if (lo >= slot) lo = slot;
        auto& hi = *reinterpret_cast<std::uint32_t*>(cmd_ctx + ctx_hi_off);
        if (hi < slot + 1u) hi = slot + 1u;

        u8* const gnm = *reinterpret_cast<u8**>(cmd_ctx + 0x08);
        if (opt) {
            *reinterpret_cast<std::uint64_t*>(gnm + gnm_dirty_off) |=
                (1ULL << ((slot + 0x10u) & 63u));
            if (cb_res != nullptr) {
                MarkGnmResourceUsage(cb_res, (1ULL << (slot & 63u)) | usage_stage_bit);
            }
        } else {
            using DirtyMaskFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t,
                                                    void*);
            ResolveFn<DirtyMaskFn>(fallback_vma)(gnm, gnm + 0xb730, slot, 1u, wrap_ptr);
        }
        *reinterpret_cast<u8**>(gnm + gnm_arr_off + static_cast<std::size_t>(slot) * 8u) = cb_res;
    };

    if (vs_slot < 0x0eu) {
        u8* const w = *reinterpret_cast<u8**>(self + 0x10);
        bind_cb_stage(*reinterpret_cast<u8**>(w), vs_slot, 0x680u, 0x6f0u, 0x6f4u, 0x78u,
                      0xc148u, 0x10000ULL, 0x2168d90ULL, w);
    }
    {
        u8* const w = *reinterpret_cast<u8**>(self + 0x10);
        bind_cb_stage(*reinterpret_cast<u8**>(w), ps_slot, 0x968u, 0x9d8u, 0x9dcu, 0x1978u,
                      0xd528u, 0x100000ULL, 0x2169370ULL, w);
    }
    if (gs_slot <= 0x0du) {
        u8* const w = *reinterpret_cast<u8**>(self + 0x10);
        bind_cb_stage(*reinterpret_cast<u8**>(w), gs_slot, 0xf38u, 0xfa8u, 0xfacu, 0xcf8u,
                      0xcb38u, 0x40000ULL, 0x2168ff0ULL, w);
    }
}

// [57] 0x0292f510 (310 B) — Material_BindShaderProgram (`in@0x292f510`, 1,191 calls/f)
// Omits all five 1-byte `ret` no-op calls (`0x21693e0`, `0x2168e00`, `0x2168f30`,
// `0x2169060`, `0x2169190`) in Mode 2.
void PS4_SYSV_ABI GameEngine_Material_BindShaderProgram(u8* perm, u8* cmd_ctx) noexcept {
    using GetShaderFn = void*(PS4_SYSV_ABI*)(void*);
    using SetNoopFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
    const bool opt = NativeOptActive();
    u8* const gnm = *reinterpret_cast<u8**>(cmd_ctx + 0x08);

    auto bind_stage = [opt, cmd_ctx, gnm](void* holder, std::size_t ctx_off, std::size_t gnm_off,
                                          std::uint64_t noop_vma) noexcept {
        void* sh = nullptr;
        if (holder != nullptr) {
            auto* vt = *reinterpret_cast<void** const*>(holder);
            sh = reinterpret_cast<GetShaderFn>(vt[0x18 / 8])(holder);
        }
        *reinterpret_cast<void**>(cmd_ctx + ctx_off) = sh;
        if (!opt) {
            ResolveFn<SetNoopFn>(noop_vma)(gnm, gnm + 0xb730, sh);
        }
        *reinterpret_cast<void**>(gnm + gnm_off) = sh;
    };

    bind_stage(*reinterpret_cast<void**>(perm + 0x08), 0x0a68u, 0xd598u, 0x21693e0ULL); // PS
    bind_stage(*reinterpret_cast<void**>(perm + 0x00), 0x0780u, 0xc1b8u, 0x2168e00ULL); // VS
    bind_stage(*reinterpret_cast<void**>(perm + 0x10), 0x1320u, 0xc6b0u, 0x2168f30ULL); // HS/DS
    bind_stage(*reinterpret_cast<void**>(perm + 0x18), 0x1038u, 0xcba8u, 0x2169060ULL); // GS
    bind_stage(*reinterpret_cast<void**>(perm + 0x20), 0x0d50u, 0xd0a0u, 0x2169190ULL); // DS/CS
}

} // extern "C"

// ============================================================================
// Batch 16 — ModelDraw_FilterAndDispatch (`0x0224df10`, 4,611 B, 430 calls/f)
//          & ModelDraw_EmitBuckets       (`0x0224f120`, 4,869 B, 430+ calls/f)
// Completes 100% native C++20 coverage of the BVH -> WorldModelNode -> MapModelObj
// -> ModelDraw -> InstancingManager / GXCmdQueue_PushOp3 pipeline, removes the
// cross-CCD contended debug `lock inc [0x56c3dbc]` in Mode 2, compacts the 0x160
// draw-param init/copy into AVX2 memcpy, skips dead 0x70-byte frame-pool allocs on
// the single-Op3 path, and hoists view-space depth-key division out of the bucket loop.
// ============================================================================

namespace {

struct ModelEmitBucket {
    std::uint32_t queue_id;
    std::uint32_t shader_pass;
    std::uint32_t mat_mask;
};
static_assert(sizeof(ModelEmitBucket) == 12u);

struct ModelEmitBundle {
    u8* p00_draw_param;        // +0x00
    u8* p08_item_ctx;          // +0x08
    u8* p10_emit_params;       // +0x10
    u8* p18_model_res;         // +0x18
    u8* p20_skin_cache;        // +0x20
    void* p28_motion;          // +0x28
    void* p30_light_env;       // +0x30
    std::uint64_t p38_vis_lo;  // +0x38
    std::uint64_t p40_vis_hi;  // +0x40
    void* p48_extra_cb;        // +0x48
};
static_assert(sizeof(ModelEmitBundle) == 0x50u);

alignas(16) const std::array<std::uint32_t, 0x160u / 4u> kModelDrawParam160Defaults = []() {
    std::array<std::uint32_t, 0x160u / 4u> d{};
    constexpr std::uint32_t kF1 = 0x3f800000u;     // 1.0f
    constexpr std::uint32_t kFN100 = 0xc2c80000u;  // -100.0f
    constexpr std::uint32_t kFP100 = 0x42c80000u;  // +100.0f
    constexpr std::uint32_t kNeg1 = 0xffffffffu;
    d[0x000 / 4] = kF1;    d[0x004 / 4] = kF1;
    d[0x010 / 4] = kF1;    d[0x014 / 4] = kF1;
    d[0x020 / 4] = kF1;    d[0x024 / 4] = kF1;
    d[0x030 / 4] = kF1;    d[0x034 / 4] = kF1;
    d[0x050 / 4] = kF1;    d[0x054 / 4] = kF1;    d[0x058 / 4] = kF1;    d[0x05c / 4] = kF1;
    d[0x060 / 4] = kNeg1;  d[0x064 / 4] = kNeg1;
    d[0x088 / 4] = kFN100; d[0x08c / 4] = kFN100; d[0x090 / 4] = kFN100;
    d[0x094 / 4] = kFP100; d[0x098 / 4] = kFP100; d[0x09c / 4] = kFP100;
    d[0x0a0 / 4] = 0x000000ffu;
    d[0x0c4 / 4] = kNeg1;  d[0x0cc / 4] = kNeg1;
    d[0x0d0 / 4] = kNeg1;  d[0x0d4 / 4] = kNeg1;  d[0x0d8 / 4] = kNeg1;  d[0x0dc / 4] = kNeg1;
    d[0x0e0 / 4] = kF1;    d[0x0e4 / 4] = kF1;    d[0x0e8 / 4] = kF1;    d[0x0ec / 4] = kF1;
    d[0x150 / 4] = kF1;    d[0x154 / 4] = kF1;
    return d;
}();

[[gnu::always_inline]] inline void CopyOrInitModelDrawParam160(u8* dst, const u8* src) noexcept {
    if (src != nullptr) [[likely]] {
        std::memcpy(dst, src, 0x160u);
        // Zero the four uncopied struct-padding holes to stay 100% bit-identical to PS4 copy.
        std::memset(dst + 0x0a5u, 0, 11u);
        *reinterpret_cast<std::uint32_t*>(dst + 0x11cu) = 0u;
        *reinterpret_cast<std::uint32_t*>(dst + 0x134u) = 0u;
        *reinterpret_cast<std::uint32_t*>(dst + 0x15cu) = 0u;
    } else {
        std::memcpy(dst, kModelDrawParam160Defaults.data(), 0x160u);
    }
}

[[gnu::always_inline]] inline void* PopMotionPool258() noexcept {
    u8* const gx_dev = *GuestPtr<u8*>(0x55406c8ULL);
    u8* const pool = *reinterpret_cast<u8**>(gx_dev + 0x258);
    u8* const cur_worker = *GuestTlsSlot<u8*>(0x53e4658ULL);
    const std::uint32_t wid = *reinterpret_cast<const std::uint32_t*>(cur_worker + 0xa0);
    auto* const cur_arr = *reinterpret_cast<std::uint32_t**>(pool + 0x10);
    auto* const base_arr = *reinterpret_cast<std::uint32_t**>(pool + 0x18);
    auto* const cap_arr = *reinterpret_cast<std::uint32_t**>(pool + 0x20);
    const std::uint32_t base = base_arr[wid];
    std::uint32_t cur = cur_arr[wid];
    std::uint32_t cap = cap_arr[wid];
    if (cur >= cap) [[unlikely]] {
        using RefillFn = std::uint32_t(PS4_SYSV_ABI*)(void*, void*, std::uint32_t);
        void** const table = *reinterpret_cast<void***>(pool + 0x08);
        cap = ResolveFn<RefillFn>(0x0e31820ULL)(*reinterpret_cast<void**>(pool), table + base,
                                                *reinterpret_cast<const std::uint32_t*>(pool + 0x28));
        cap_arr[wid] = cap;
        cur = 0u;
    }
    if (cur < cap) [[likely]] {
        void** const table = *reinterpret_cast<void***>(pool + 0x08);
        void* const res = table[base + cur];
        cur_arr[wid] = cur + 1u;
        return res;
    }
    return nullptr;
}

[[gnu::always_inline]] inline std::uint32_t ComputeModelDepthKey(const float* sphere,
                                                                 const u8* pass_ctx,
                                                                 float depth_bias) noexcept {
    const float* const plane = reinterpret_cast<const float*>(pass_ctx + 0x240);
    const float z = sphere[0] * plane[0] + sphere[1] * plane[1] + sphere[2] * plane[2] + plane[3];
    const u8* const cam = *reinterpret_cast<const u8* const*>(pass_ctx + 0x3f8);
    const float far_z = *reinterpret_cast<const float*>(cam + 0x58);
    const float near_z = far_z * (-0.1f);
    const float scaled = ((z - near_z) + depth_bias) / (far_z - near_z) * 65535.0f;
    std::uint32_t key = 0u;
    if (!(0.0f > scaled)) {
        key = (scaled > 65535.0f) ? 0xffffu
                                  : static_cast<std::uint32_t>(static_cast<std::int32_t>(scaled));
    }
    if (key > 0xffffu) {
        key = 0u;
    }
    return key;
}

} // namespace

extern "C" {

// [58] 0x0224f120 (4,869 B) — ModelDraw_EmitBuckets
void PS4_SYSV_ABI GameEngine_ModelDraw_EmitBuckets(u8* obj, u8* pass_ctx, const void* buckets_raw,
                                                   std::uint32_t bucket_count, const float* sphere,
                                                   void* bundle_raw, float depth_bias) noexcept {
    const auto* const buckets = static_cast<const ModelEmitBucket*>(buckets_raw);
    auto* const bundle = static_cast<ModelEmitBundle*>(bundle_raw);
    const bool opt = NativeOptActive();

    u8* const draw_param_src = bundle->p00_draw_param;
    u8* const emit_params = bundle->p10_emit_params;
    u8* const model_res = bundle->p18_model_res;
    u8* const skin_cache = bundle->p20_skin_cache;

    void* ovr_ptr = nullptr;
    if (u8* const p18 = *reinterpret_cast<u8**>(emit_params + 0x18)) {
        const u8* const vec = *reinterpret_cast<const u8* const*>(p18 + 0x08);
        const std::uint64_t diff = *reinterpret_cast<const std::uint64_t*>(vec + 0x10) -
                                   *reinterpret_cast<const std::uint64_t*>(vec + 0x08);
        const std::uint32_t cnt = static_cast<std::uint32_t>(diff >> 4) * 0x38e38e39u;
        if (cnt != 0u) {
            ovr_ptr = p18;
        }
    }

    auto alloc_pool = [opt, pass_ctx](std::size_t bytes, std::uint32_t align) noexcept -> u8* {
        u8* const linear_buf = *reinterpret_cast<u8**>(pass_ctx + 0x450) + 0x38;
        if (opt) {
            return GameEngine_GXLinearBuf_Alloc(linear_buf, bytes, align);
        }
        using AllocFn = u8*(PS4_SYSV_ABI*)(void*, std::size_t, std::uint32_t);
        return ResolveFn<AllocFn>(0x00e45560ULL)(linear_buf, bytes, align);
    };

    u8* const param_buf = alloc_pool(0x160u, 0x10u);
    if (param_buf != nullptr) [[likely]] {
        CopyOrInitModelDrawParam160(param_buf, draw_param_src);
        if (*reinterpret_cast<void* const*>(emit_params + 0x20) == nullptr) {
            param_buf[0xa4] &= 0xfeu;
        }
        *reinterpret_cast<void**>(param_buf + 0x100) = bundle->p30_light_env;
    }

    u8* const draw_meta = alloc_pool(0x100u, 0x10u);
    if (draw_meta != nullptr) [[likely]] {
        std::memset(draw_meta, 0, 0x100u);
    }

    bool use_single_op3 = true;
    std::uint8_t inst_flag_1c = 0u;
    if (model_res != nullptr && skin_cache != nullptr) {
        u8* const render_sys = *GuestPtr<u8*>(0x5540dd8ULL);
        if (render_sys[0x78c2] == 0u) {
            use_single_op3 = false;
            if (*GuestPtr<u8>(0x513acd8ULL) != 0u &&
                *reinterpret_cast<void* const*>(emit_params + 0x20) == nullptr) {
                bool extra_cb_blocks = false;
                if (void* const cb48 = bundle->p48_extra_cb) {
                    using CheckCbFn = std::uint8_t(PS4_SYSV_ABI*)(void*);
                    auto* const vt = *reinterpret_cast<void** const*>(cb48);
                    extra_cb_blocks = (reinterpret_cast<CheckCbFn>(vt[0x10 / 8])(cb48) != 0u);
                }
                if (!extra_cb_blocks) {
                    const u8* const owner_model =
                        *reinterpret_cast<const u8* const*>(skin_cache + 0xb0);
                    const std::int32_t cur_slot =
                        *reinterpret_cast<const std::int32_t*>(skin_cache + 0x98);
                    if (owner_model[0x200] != 0u &&
                        *reinterpret_cast<void* const*>(
                            skin_cache + static_cast<std::ptrdiff_t>(cur_slot) * 8 + 0x20) !=
                            nullptr &&
                        model_res[0x25a] == 0u) {
                        const std::uint32_t sk_cnt =
                            *reinterpret_cast<const std::uint32_t*>(skin_cache + 0xa0);
                        if (sk_cnt == 1u) {
                            inst_flag_1c = 1u;
                        } else if (sk_cnt < 0x401u && render_sys[0x78c0] != 0u) {
                            inst_flag_1c = 1u;
                        }
                    }
                }
            }
        }
    }

    const std::uint32_t base_dkey = ComputeModelDepthKey(sphere, pass_ctx, depth_bias);

    auto push_op3 = [opt, pass_ctx, obj](std::uint32_t queue_id, std::uint32_t qdepth,
                                         void* arg0, void* arg1) noexcept {
        pass_ctx[0x400] = 1u;
        pass_ctx[0x401] = 1u;
        pass_ctx[0x403] = 0u;
        *reinterpret_cast<std::uint32_t*>(pass_ctx + 0x118) = queue_id;
        *reinterpret_cast<std::uint32_t*>(pass_ctx + 0x11c) = qdepth;
        void* arg16[2] = {arg0, arg1};
        if (opt) {
            GameEngine_GXCmdQueue_PushOp3(pass_ctx, obj, arg16);
        } else {
            using PushOp3Fn = void(PS4_SYSV_ABI*)(void*, void*, const void*);
            ResolveFn<PushOp3Fn>(0x0228e6a0ULL)(pass_ctx, obj, arg16);
        }
        pass_ctx[0x400] = 0u;
        pass_ctx[0x403] = 0u;
        pass_ctx[0x402] = 0u;
        if (pass_ctx[0x401] == 0u) {
            u8* const stream = *reinterpret_cast<u8**>(pass_ctx + 0x450);
            if (opt) {
                (void)GameEngine_GXCmdStream_AllocCmd(stream, 0xffu, 0u, 4u);
            } else {
                using AllocCmdFn = u8*(PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t,
                                                      std::size_t);
                (void)ResolveFn<AllocCmdFn>(0x02289bb0ULL)(stream, 0xffu, 0u, 4u);
            }
        }
        *reinterpret_cast<std::uint32_t*>(pass_ctx + 0x11c) = 0u;
    };

    const std::uint32_t model_mat_mask =
        model_res ? *reinterpret_cast<const std::uint32_t*>(model_res + 0x248) : 0xffffffffu;

    for (std::uint32_t i = 0u; i < bucket_count; ++i) {
        const auto& b = buckets[i];
        if (model_res != nullptr && (model_mat_mask & b.mat_mask) == 0u) {
            continue;
        }

        if (use_single_op3) {
            if (!opt) {
                // Mode-1 parity: PS4 allocates and discards this 0x70-byte instancing item.
                if (u8* const dead_item = alloc_pool(0x70u, 8u)) {
                    std::memset(dead_item, 0, 0x60u);
                    *reinterpret_cast<u8**>(dead_item + 0x60) = param_buf;
                    *reinterpret_cast<u8**>(dead_item + 0x68) = draw_meta;
                }
            }
            u8* const op3 = alloc_pool(0x1b0u, 0x10u);
            if (op3 != nullptr) [[likely]] {
                CopyOrInitModelDrawParam160(op3 + 0x10, draw_param_src);
                *reinterpret_cast<std::uint32_t*>(op3 + 0x00) = b.shader_pass;
                *reinterpret_cast<std::uint32_t*>(op3 + 0x04) = b.mat_mask;
                op3[0x1a8] = 0u;
                *reinterpret_cast<void**>(op3 + 0x188) = *reinterpret_cast<void**>(emit_params + 0x10);
                *reinterpret_cast<void**>(op3 + 0x190) = ovr_ptr;
                op3[0x174] = emit_params[0x04];
                op3[0x175] = emit_params[0x05];
                op3[0x176] = emit_params[0x06];
                *reinterpret_cast<std::uint32_t*>(op3 + 0x170) =
                    *reinterpret_cast<const std::uint32_t*>(emit_params + 0x00);
                *reinterpret_cast<void**>(op3 + 0x198) = *reinterpret_cast<void**>(emit_params + 0xa0);
                if (*reinterpret_cast<void* const*>(emit_params + 0x20) == nullptr) {
                    op3[0xb4] &= 0xfeu;
                }
                *reinterpret_cast<void**>(op3 + 0x110) = bundle->p30_light_env;
                op3[0x177] = (skin_cache != nullptr && skin_cache[0xa4] != 0u) ? 1u : 0u;
                *reinterpret_cast<void**>(op3 + 0x1a0) = bundle->p28_motion;
                *reinterpret_cast<void**>(op3 + 0x178) = nullptr;
                *reinterpret_cast<void**>(op3 + 0x180) = *reinterpret_cast<void**>(emit_params + 0x90);
            }
            const std::uint32_t qdepth =
                (pass_ctx[0x405u + b.queue_id] == 1u) ? (0xffffu - base_dkey) : base_dkey;
            push_op3(b.queue_id, qdepth, bundle->p08_item_ctx, op3);
            continue;
        }

        u8* const item = alloc_pool(0x70u, 8u);
        if (item != nullptr) [[likely]] {
            std::memset(item, 0, 0x60u);
            *reinterpret_cast<u8**>(item + 0x60) = param_buf;
            *reinterpret_cast<u8**>(item + 0x68) = draw_meta;
        }

        constexpr std::uint64_t kNonInstQueueMask = 0x0020003200000000ULL;
        const bool queue_blocks_inst =
            (b.queue_id <= 0x35u) && (((kNonInstQueueMask >> b.queue_id) & 1ULL) != 0ULL);
        const bool can_instance =
            !queue_blocks_inst && (emit_params[0x07] != 0u) &&
            (*reinterpret_cast<void* const*>(emit_params + 0x10) == nullptr) &&
            (ovr_ptr == nullptr);

        if (can_instance) {
            if (draw_param_src != nullptr) {
                *reinterpret_cast<u8**>(item + 0x20) = param_buf;
                *reinterpret_cast<u8**>(item + 0x28) = param_buf;
                *reinterpret_cast<u8**>(item + 0x30) = param_buf + 0xb0;
                *reinterpret_cast<u8**>(item + 0x38) = param_buf + 0xe0;
            }
            const std::uint8_t flag1c = (b.shader_pass != 4u) ? inst_flag_1c : 0u;
            item[0x1c] = flag1c;
            if (flag1c == 0u) {
                *reinterpret_cast<void**>(item + 0x30) = nullptr;
                if (b.shader_pass != 4u) {
                    *reinterpret_cast<void**>(item + 0x38) = nullptr;
                }
            } else {
                *reinterpret_cast<void**>(item + 0x38) = nullptr;
            }
            *reinterpret_cast<std::uint16_t*>(item + 0x18) =
                static_cast<std::uint16_t>(b.queue_id);
            item[0x1a] = static_cast<u8>(b.shader_pass);
            item[0x1b] = static_cast<u8>(b.mat_mask);
            *reinterpret_cast<u8**>(item + 0x00) = model_res;
            *reinterpret_cast<void**>(item + 0x10) = *reinterpret_cast<void**>(emit_params + 0xa0);
            item[0x0c] = emit_params[0x04];
            item[0x0d] = emit_params[0x05];
            item[0x0e] = emit_params[0x06];
            *reinterpret_cast<std::uint32_t*>(item + 0x08) =
                *reinterpret_cast<const std::uint32_t*>(emit_params + 0x00);
            item[0x0f] = skin_cache[0xa4];

            if (item != nullptr) [[likely]] {
                u8* cur = pass_ctx;
                while (*reinterpret_cast<const std::uint32_t*>(cur + 0x520) == 1u) {
                    u8* const parent = *reinterpret_cast<u8**>(cur + 0x840);
                    if (parent == nullptr) {
                        break;
                    }
                    cur = parent;
                }
                if (u8* const inst_mgr = *reinterpret_cast<u8**>(cur + 0x858)) {
                    if (opt) {
                        GameEngine_InstancingManager_AddInstance(inst_mgr, item);
                    } else {
                        using AddInstFn = void(PS4_SYSV_ABI*)(void*, void*);
                        ResolveFn<AddInstFn>(0x02259f10ULL)(inst_mgr, item);
                    }
                }
            }
        } else {
            if (draw_param_src != nullptr) {
                *reinterpret_cast<u8**>(item + 0x20) = param_buf;
                *reinterpret_cast<void**>(item + 0x28) = nullptr;
                *reinterpret_cast<void**>(item + 0x30) = nullptr;
                *reinterpret_cast<void**>(item + 0x38) = nullptr;
            }
            item[0x1c] = 0u;
            *reinterpret_cast<std::uint16_t*>(item + 0x18) =
                static_cast<std::uint16_t>(b.queue_id);
            item[0x1a] = static_cast<u8>(b.shader_pass);
            item[0x1b] = static_cast<u8>(b.mat_mask);
            *reinterpret_cast<u8**>(item + 0x00) = model_res;
            *reinterpret_cast<void**>(item + 0x10) = *reinterpret_cast<void**>(emit_params + 0xa0);
            item[0x0c] = emit_params[0x04];
            item[0x0d] = emit_params[0x05];
            item[0x0e] = emit_params[0x06];
            *reinterpret_cast<std::uint32_t*>(item + 0x08) =
                *reinterpret_cast<const std::uint32_t*>(emit_params + 0x00);
            item[0x0f] = skin_cache[0xa4];

            const std::uint32_t qdepth =
                (pass_ctx[0x405u + b.queue_id] == 1u) ? (0xffffu - base_dkey) : base_dkey;
            push_op3(b.queue_id, qdepth, item, nullptr);
        }
    }

    if (draw_meta != nullptr) [[likely]] {
        *reinterpret_cast<std::uint32_t*>(draw_meta + 0x50) = base_dkey;
        *reinterpret_cast<u8**>(draw_meta + 0x08) = skin_cache;
        *reinterpret_cast<u8**>(draw_meta + 0x48) = obj;
        u8* const obj08 = *reinterpret_cast<u8**>(obj + 0x08);
        *reinterpret_cast<u8**>(draw_meta + 0x10) = obj08;
        u8* const ep90 = *reinterpret_cast<u8**>(emit_params + 0x90);
        if (obj08 != nullptr) {
            std::memcpy(draw_meta + 0x80, emit_params + 0x30, 0x60u);
            *reinterpret_cast<u8**>(obj08 + 0x30) = ep90;
            *reinterpret_cast<void**>(obj08 + 0x38) = bundle->p48_extra_cb;
        }
        *reinterpret_cast<std::uint32_t*>(draw_meta + 0x54) = 0u;
        *reinterpret_cast<u8**>(draw_meta + 0x58) = ep90;
        if (ep90 != nullptr && draw_param_src != nullptr) {
            std::memcpy(ep90 + 0x3c8, draw_param_src + 0xb0, 16u);
        }
        *reinterpret_cast<void**>(draw_meta + 0x60) = *reinterpret_cast<void**>(emit_params + 0x10);
        *reinterpret_cast<void**>(draw_meta + 0x70) = *reinterpret_cast<void**>(emit_params + 0x18);
        *reinterpret_cast<void**>(draw_meta + 0x18) = *reinterpret_cast<void**>(emit_params + 0x20);
        *reinterpret_cast<void**>(draw_meta + 0x78) = bundle->p28_motion;
        if (draw_param_src != nullptr) {
            *reinterpret_cast<std::uint64_t*>(draw_meta + 0x20) =
                *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd0);
            *reinterpret_cast<std::uint64_t*>(draw_meta + 0x28) =
                *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd8);
        }
        *reinterpret_cast<std::uint64_t*>(draw_meta + 0x30) = bundle->p38_vis_lo;
        *reinterpret_cast<std::uint64_t*>(draw_meta + 0x38) = bundle->p40_vis_hi;
        *reinterpret_cast<void**>(draw_meta + 0xe8) = bundle->p30_light_env;
        *reinterpret_cast<u8**>(draw_meta + 0xe0) = param_buf;
    }
}

// [59] 0x0224df10 (4,611 B) — ModelDraw_FilterAndDispatch
void PS4_SYSV_ABI GameEngine_ModelDraw_FilterAndDispatch(u8* obj, u8* pass_ctx, const u8* flags2,
                                                         u8* draw_param_src, u8* draw_item_ctx,
                                                         const float* sphere, float depth_bias,
                                                         u8* emit_params, u8* model_res,
                                                         u8* skin_cache) noexcept {
    std::uint32_t layer = flags2[0];
    if (draw_param_src != nullptr && layer == 2u) {
        const u8 a1 = draw_param_src[0xa1];
        bool check_alpha = false;
        bool force_25 = false;
        if (a1 == 0u) {
            const std::int8_t a0 = static_cast<std::int8_t>(draw_param_src[0xa0]);
            if (static_cast<std::uint32_t>(static_cast<std::int32_t>(a0) + 1) >= 2u) {
                if (a0 == 1) {
                    check_alpha = true;
                } else {
                    force_25 = true;
                }
            }
        } else if (a1 == 1u) {
            check_alpha = true;
        } else {
            if (draw_param_src[0xa0] == 1u) {
                check_alpha = true;
            } else {
                force_25 = true;
            }
        }
        if (check_alpha) {
            const float alpha = *reinterpret_cast<const float*>(draw_param_src + 0xec);
            if (!(alpha == 1.0f)) {
                force_25 = true;
            }
        }
        if (force_25) {
            layer = 0x25u;
        }
    }

    const std::uint32_t pass_id = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x114);
    if (draw_param_src != nullptr && pass_id == 0x36u && draw_param_src[0xa3] == 0u) {
        return;
    }
    if (draw_param_src != nullptr && draw_param_src[0xa3] != 0u) {
        pass_ctx[0x823] = 1u;
    }
    if (layer == 0x24u && pass_id == 0x35u) {
        return;
    }

    ModelEmitBundle bundle{};
    bundle.p00_draw_param = draw_param_src;
    bundle.p08_item_ctx = draw_item_ctx;
    bundle.p10_emit_params = emit_params;
    bundle.p18_model_res = model_res;
    bundle.p20_skin_cache = skin_cache;
    bundle.p28_motion = nullptr;
    bundle.p30_light_env = nullptr;
    bundle.p38_vis_lo = ~0ULL;
    bundle.p40_vis_hi = ~0ULL;
    bundle.p48_extra_cb = *reinterpret_cast<void**>(emit_params + 0x98);

    const bool opt = NativeOptActive();
    std::uint64_t vis_lo = ~0ULL;
    std::uint64_t vis_hi = ~0ULL;

    if (model_res != nullptr) {
        if (model_res[0x24e] != 0u && bundle.p48_extra_cb == nullptr) {
            bundle.p48_extra_cb =
                (*GuestPtr<u8>(0x513b310ULL) != 0u) ? GuestPtr<void>(0x53bf1f0ULL) : nullptr;
        }
        if (*reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x490) == 1u &&
            skin_cache != nullptr &&
            *reinterpret_cast<const std::uint32_t*>(skin_cache + 0xa0) == 1u) {
            const u8* const owner_model = *reinterpret_cast<const u8* const*>(skin_cache + 0xb0);
            const std::int32_t cur_slot = *reinterpret_cast<const std::int32_t*>(skin_cache + 0x98);
            const float* const cur_mat =
                (owner_model[0x200] != 0u)
                    ? *reinterpret_cast<const float* const*>(
                          skin_cache + static_cast<std::ptrdiff_t>(cur_slot) * 8 + 0x20)
                    : nullptr;
            u8* const frustum = cur_mat ? *reinterpret_cast<u8**>(pass_ctx + 0x3f0) : nullptr;
            if (frustum != nullptr) {
                if (!opt) {
                    // Pure debug stat counter (only zeroed once/frame in GXFeedBackBlurRenderPass).
                    // Omitted in Mode 2 to eliminate cross-CCD atomic ping-pong across 12 GXWorkers.
                    __atomic_fetch_add(GuestPtr<std::uint32_t>(0x56c3dbcULL), 1u, __ATOMIC_SEQ_CST);
                }
                const u8* const aabb_begin = *reinterpret_cast<const u8* const*>(model_res + 0xd0);
                const u8* const aabb_end = *reinterpret_cast<const u8* const*>(model_res + 0xd8);
                if (aabb_begin != aabb_end) {
                    // Compute columns of M_delta = M_cur * inv(M_bind) (3x4 affine matrices).
                    const float* const bm = *reinterpret_cast<const float* const*>(model_res + 0x70);
                    const float b00 = bm[0], b01 = bm[1], b02 = bm[2], b03 = bm[3];
                    const float b10 = bm[4], b11 = bm[5], b12 = bm[6], b13 = bm[7];
                    const float b20 = bm[8], b21 = bm[9], b22 = bm[10], b23 = bm[11];

                    const float c00 = b11 * b22 - b12 * b21;
                    const float c01 = b02 * b21 - b01 * b22;
                    const float c02 = b01 * b12 - b02 * b11;
                    const float c10 = b12 * b20 - b10 * b22;
                    const float c11 = b00 * b22 - b02 * b20;
                    const float c12 = b02 * b10 - b00 * b12;
                    const float c20 = b10 * b21 - b11 * b20;
                    const float c21 = b01 * b20 - b00 * b21;
                    const float c22 = b00 * b11 - b01 * b10;

                    const float inv_det = 1.0f / (b00 * c00 + b01 * c10 + b02 * c20);
                    const float i00 = c00 * inv_det, i01 = c01 * inv_det, i02 = c02 * inv_det;
                    const float i10 = c10 * inv_det, i11 = c11 * inv_det, i12 = c12 * inv_det;
                    const float i20 = c20 * inv_det, i21 = c21 * inv_det, i22 = c22 * inv_det;
                    const float it0 = -(i00 * b03 + i01 * b13 + i02 * b23);
                    const float it1 = -(i10 * b03 + i11 * b13 + i12 * b23);
                    const float it2 = -(i20 * b03 + i21 * b13 + i22 * b23);

                    const float m00 = cur_mat[0], m01 = cur_mat[1], m02 = cur_mat[2], m03 = cur_mat[3];
                    const float m10 = cur_mat[4], m11 = cur_mat[5], m12 = cur_mat[6], m13 = cur_mat[7];
                    const float m20 = cur_mat[8], m21 = cur_mat[9], m22 = cur_mat[10], m23 = cur_mat[11];

                    const __m128 col0 = _mm_setr_ps(
                        m00 * i00 + m01 * i10 + m02 * i20,
                        m10 * i00 + m11 * i10 + m12 * i20,
                        m20 * i00 + m21 * i10 + m22 * i20, 0.0f);
                    const __m128 col1 = _mm_setr_ps(
                        m00 * i01 + m01 * i11 + m02 * i21,
                        m10 * i01 + m11 * i11 + m12 * i21,
                        m20 * i01 + m21 * i11 + m22 * i21, 0.0f);
                    const __m128 col2 = _mm_setr_ps(
                        m00 * i02 + m01 * i12 + m02 * i22,
                        m10 * i02 + m11 * i12 + m12 * i22,
                        m20 * i02 + m21 * i12 + m22 * i22, 0.0f);
                    const __m128 col3 = _mm_setr_ps(
                        m00 * it0 + m01 * it1 + m02 * it2 + m03,
                        m10 * it0 + m11 * it1 + m12 * it2 + m13,
                        m20 * it0 + m21 * it1 + m22 * it2 + m23, 1.0f);

                    const __m128 vzero = _mm_setzero_ps();
                    const __m128 vmask_xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
                    const __m128 vw_one = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

                    using FrustumTestFn = std::int32_t(PS4_SYSV_ABI*)(void*, const void*);
                    auto* const fr_vt = *reinterpret_cast<void** const*>(frustum);
                    const auto fr_test = reinterpret_cast<FrustumTestFn>(fr_vt[0x10 / 8]);

                    const std::size_t aabb_count =
                        static_cast<std::size_t>(aabb_end - aabb_begin) / 24u;
                    alignas(16) float world_aabb[8];
                    for (std::size_t idx = 0u; idx < aabb_count; ++idx) {
                        const float* const ab =
                            reinterpret_cast<const float*>(aabb_begin + idx * 24u);
                        const __m128 mn = _mm_setr_ps(ab[0], ab[1], ab[2], 1.0f);
                        const __m128 mx = _mm_setr_ps(ab[3], ab[4], ab[5], 1.0f);
                        const __m128 ext = _mm_sub_ps(mx, mn);

                        const __m128 dx = _mm_mul_ps(col0, _mm_shuffle_ps(ext, ext, 0x00));
                        const __m128 dy = _mm_mul_ps(col1, _mm_shuffle_ps(ext, ext, 0x55));
                        const __m128 dz = _mm_mul_ps(col2, _mm_shuffle_ps(ext, ext, 0xaa));

                        const __m128 base = _mm_add_ps(
                            _mm_add_ps(_mm_mul_ps(col0, _mm_shuffle_ps(mn, mn, 0x00)),
                                       _mm_mul_ps(col1, _mm_shuffle_ps(mn, mn, 0x55))),
                            _mm_add_ps(_mm_mul_ps(col2, _mm_shuffle_ps(mn, mn, 0xaa)), col3));
                        const __m128 base_w1 = _mm_or_ps(_mm_and_ps(base, vmask_xyz), vw_one);

                        const __m128 neg_sum = _mm_add_ps(
                            _mm_add_ps(_mm_min_ps(dx, vzero), _mm_min_ps(dy, vzero)),
                            _mm_min_ps(dz, vzero));
                        const __m128 pos_sum = _mm_add_ps(
                            _mm_add_ps(_mm_max_ps(dx, vzero), _mm_max_ps(dy, vzero)),
                            _mm_max_ps(dz, vzero));

                        const __m128 wmin = _mm_or_ps(
                            _mm_and_ps(_mm_min_ps(base_w1, _mm_add_ps(base, neg_sum)), vmask_xyz),
                            vw_one);
                        const __m128 wmax = _mm_or_ps(
                            _mm_and_ps(_mm_max_ps(base_w1, _mm_add_ps(base, pos_sum)), vmask_xyz),
                            vw_one);

                        _mm_store_ps(world_aabb + 0, wmin);
                        _mm_store_ps(world_aabb + 4, wmax);

                        if (fr_test(frustum, world_aabb) == 0) {
                            if (idx < 64u) {
                                vis_lo &= ~(1ULL << idx);
                            } else if (idx < 128u) {
                                vis_hi &= ~(1ULL << (idx - 64u));
                            }
                        }
                    }
                }
            }
        }
    }

    bundle.p38_vis_lo = vis_lo;
    bundle.p40_vis_hi = vis_hi;

    alignas(16) u8 local_ep[0xb0];
    if (Vulkan::GpuSkinningEnabledGlobal()) [[unlikely]] {
        const bool is_audit = (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Audit);
        const std::uint32_t view_idx = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x110);
        const bool is_local_shadow_view = BbDynShadow::IsLocalShadowViewPass(view_idx, pass_id);
        const std::uint32_t shadow_mat_mask =
            (view_idx == 0u && pass_id == 0x3du && layer == 2u)
                ? 0x85u
                : ((((view_idx == 0u && pass_id >= 1u && pass_id <= 0x34u) ||
                     is_local_shadow_view) &&
                    layer != 0x24u)
                       ? 0x87u
                       : 0u);
        const bool want_collect =
            (model_res != nullptr && (pass_id == 0x3eu || shadow_mat_mask != 0u)) || is_audit;
        if (want_collect) {
            const void* const custom_hook =
                emit_params ? *reinterpret_cast<void* const*>(emit_params + 0x20) : nullptr;
            const std::uint64_t disp_lo =
                draw_param_src ? *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd0)
                               : ~0ULL;
            const std::uint64_t disp_hi =
                draw_param_src ? *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd8)
                               : ~0ULL;
            // Sealed Havok Cloth `p40` vtable (`0xfd3a80: lea rax,[0x52f54a0]; add rax,0x10`).
            const std::uint64_t cloth_hook_vtbl =
                static_cast<std::uint64_t>(ResolveVma(0x52f54b0ULL));
            const std::uint32_t requested_lod =
                emit_params ? *reinterpret_cast<const std::uint32_t*>(emit_params + 0x00) : 0u;
            const u8* const render_sys_ptr = *GuestPtr<const u8*>(0x5540dd8ULL);
            const bool allow_mixed_skip =
                (shadow_mat_mask != 0u && emit_params != nullptr && render_sys_ptr != nullptr &&
                 render_sys_ptr[0x78c2] == 0u);
            const std::uint32_t mapped_pass_slot =
                BbDynShadow::ShadowPassSlotIndex(view_idx, pass_id);
            const std::uint32_t collect_pass_id =
                (mapped_pass_slot != 0xFFFFFFFFu) ? mapped_pass_slot : pass_id;
            const Vulkan::GpuSkinShadowCollectResult skin_sh_res =
                Vulkan::CollectGpuSkinningModelGlobal(
                    obj, model_res, skin_cache, custom_hook, cloth_hook_vtbl, disp_lo, disp_hi,
                    collect_pass_id, static_cast<std::uint64_t>(g_ge_image_base), requested_lod,
                    shadow_mat_mask, vis_lo, vis_hi, allow_mixed_skip, emit_params, draw_param_src);
            if (shadow_mat_mask != 0u) {
                if (skin_sh_res.skip_entire_shadow_emit) {
                    return;
                }
                if (allow_mixed_skip &&
                    (skin_sh_res.clear_vis_lo | skin_sh_res.clear_vis_hi) != 0ULL) {
                    bundle.p38_vis_lo &= ~skin_sh_res.clear_vis_lo;
                    bundle.p40_vis_hi &= ~skin_sh_res.clear_vis_hi;
                    std::memcpy(local_ep, emit_params, sizeof(local_ep));
                    local_ep[0x07] = 0u; // Force SingleModelDraw_Op3 (modeFlag==0 honors vis_lo/hi)
                    bundle.p10_emit_params = local_ep;
                }
            }
        }
    }

    const std::uint32_t pass_mode = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x524);
    if (pass_mode == 2u && draw_param_src != nullptr) {
        u8* const render_sys = *GuestPtr<u8*>(0x5540dd8ULL);
        const float f118 = *reinterpret_cast<const float*>(draw_param_src + 0x118);
        const float f130 = *reinterpret_cast<const float*>(draw_param_src + 0x130);
        static const int kIdxLightEnvFindOrInsert = BbGameEngine::FindEntryIndexByVma(0x022193d0ULL);
        if (opt && kIdxLightEnvFindOrInsert >= 0 &&
            BbGameEngine::IsEntryActive(static_cast<std::size_t>(kIdxLightEnvFindOrInsert))) {
            bundle.p30_light_env = reinterpret_cast<void*>(
                GameEngine_LightEnvTable_FindOrInsert(render_sys + 0x5898, draw_param_src + 0x108,
                                                      draw_param_src + 0x110, draw_param_src + 0x120,
                                                      draw_param_src + 0x128, f118, f130));
        } else {
            using Sub22193d0Fn =
                void*(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, float, float);
            bundle.p30_light_env = ResolveFn<Sub22193d0Fn>(0x022193d0ULL)(
                render_sys + 0x5898, draw_param_src + 0x108, draw_param_src + 0x110,
                draw_param_src + 0x120, draw_param_src + 0x128, f118, f130);
        }
    }

    // Step 3.2B-2 (Phase B): Skinned G-Buffer MDI collector & safe per-submesh legacy skip
    // strictly on Main Scene (`pass_id == 0x3e && view_idx == 0`). Zero skipping in Audit/ForceLegacy.
    Vulkan::GpuSkinGbufCollectResult skin_gbuf_res{};
    if (Vulkan::GpuSkinGbufAuditEnabledGlobal() && pass_id == 0x3eu && model_res != nullptr)
        [[unlikely]] {
        const std::uint32_t view_idx = *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x110);
        if (view_idx == 0u) {
            const std::uint64_t disp_lo =
                draw_param_src ? *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd0)
                               : ~0ULL;
            const std::uint64_t disp_hi =
                draw_param_src ? *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd8)
                               : ~0ULL;
            const std::uint32_t requested_lod =
                emit_params ? *reinterpret_cast<const std::uint32_t*>(emit_params + 0x00) : 0u;
            const std::uint64_t cloth_hook_vtbl =
                static_cast<std::uint64_t>(ResolveVma(0x52f54b0ULL));
            const u8* const render_sys_ptr = *GuestPtr<const u8*>(0x5540dd8ULL);
            const bool allow_gbuf_mixed_skip =
                (emit_params != nullptr && render_sys_ptr != nullptr &&
                 render_sys_ptr[0x78c2] == 0u);
            skin_gbuf_res = Vulkan::CollectGpuSkinningGbufGlobal(
                obj, model_res, skin_cache, emit_params, draw_param_src, bundle.p30_light_env,
                bundle.p48_extra_cb, cloth_hook_vtbl, pass_mode, layer, disp_lo, disp_hi, vis_lo,
                vis_hi, requested_lod, static_cast<std::uint64_t>(g_ge_image_base),
                allow_gbuf_mixed_skip);
        }
    }

    const bool xray_b =
        opt && Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(obj) >> 5u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);

    auto emit_buckets_with = [opt, xray_b, obj, pass_ctx, sphere](const ModelEmitBucket* b,
                                                                  std::uint32_t n, float bias,
                                                                  ModelEmitBundle& bnd) noexcept {
        const std::uint64_t te0 = xray_b ? __rdtsc() : 0ULL;
        static const int kIdxModelDrawEmitBuckets = BbGameEngine::FindEntryIndexByVma(0x0224f120ULL);
        if (opt && kIdxModelDrawEmitBuckets >= 0 &&
            BbGameEngine::IsEntryActive(static_cast<std::size_t>(kIdxModelDrawEmitBuckets))) {
            GameEngine_ModelDraw_EmitBuckets(obj, pass_ctx, b, n, sphere, &bnd, bias);
        } else {
            using EmitFn = void(PS4_SYSV_ABI*)(void*, void*, const void*, std::uint32_t,
                                               const void*, void*, float);
            ResolveFn<EmitFn>(0x0224f120ULL)(obj, pass_ctx, b, n, sphere, &bnd, bias);
        }
        if (xray_b) [[unlikely]] {
            const std::uint64_t te1 = __rdtsc();
            if (te1 >= te0) {
                RecordCmd294SampleRaw((0x05ULL << 56u) | 0x0224f120ULL, (te1 - te0) << 3u, 8ULL);
            }
        }
    };
    auto emit_buckets = [&emit_buckets_with, &bundle](const ModelEmitBucket* b, std::uint32_t n,
                                                      float bias) noexcept {
        emit_buckets_with(b, n, bias, bundle);
    };

    if ((pass_id - 0x35u) < 8u || pass_id == 0x3eu) {
        ModelEmitBucket buckets[8];
        std::uint32_t n = 0u;
        float final_bias = depth_bias;

        if (pass_id == 0x36u) {
            buckets[0] = {0x25u, 0u, 0xffu};
            n = 1u;
        } else if (pass_mode == 1u) {
            void* p_for_1c = nullptr;
            if (*GuestPtr<u8>(0x513acc5ULL) != 0u && emit_params[0x08] != 0u) {
                if (layer == 0x1cu) {
                    p_for_1c = PopMotionPool258();
                } else if (layer == 2u) {
                    (void)PopMotionPool258();
                    p_for_1c = PopMotionPool258();
                }
            }
            if (layer == 0x1cu) {
                bundle.p28_motion = p_for_1c;
                buckets[0] = {5u, 3u, 0xffu};
                buckets[1] = {0x15u, 4u, 0xffu};
                n = 2u;
            } else if (layer == 2u) {
                bundle.p28_motion = nullptr;
                if (model_res != nullptr && model_res[0x258] != 0u) {
                    buckets[n++] = {0x1du, 0u, 0x40u};
                }
                buckets[n++] = {4u, 3u, 0x85u};
                buckets[n++] = {0x14u, 4u, 0x85u};
                buckets[n++] = {5u, 3u, 0x08u};
                buckets[n++] = {0x15u, 4u, 0x08u};
                buckets[n++] = {0x25u, 0u, 0x02u};
            } else if (layer == 0x24u) {
                buckets[0] = {0x21u, 8u, 0xffu};
                buckets[1] = {0x24u, 0u, 0xffu};
                n = 2u;
            } else {
                buckets[0] = {layer, 0u, 0xffu};
                n = 1u;
            }
        } else if (pass_mode == 2u) {
            if (layer == 0x1cu) {
                buckets[n++] = {5u, 5u, 0xffu};
                if (pass_ctx[0x52e] != 0u && model_res != nullptr && model_res[0x253] != 0u &&
                    *GuestPtr<u8>(0x513acc4ULL) != 0u) {
                    buckets[n++] = {0x0au, 6u, 0xffu};
                }
            } else if (layer == 2u) {
                // Step 3.2B-2: Selective G-Buffer-only legacy skip (`{4,5,1}/{4,5,4}/{4,5,5}`);
                // forward/aux/emissive/alpha/Pass-0x2e-velocity buckets NEVER get masked or skipped!
                if (!skin_gbuf_res.skip_entire_gbuf_emit) {
                    const bool partial_gbuf_skip =
                        (skin_gbuf_res.clear_vis_lo | skin_gbuf_res.clear_vis_hi) != 0ULL;
                    if (partial_gbuf_skip) {
                        ModelEmitBucket gbuf_b[2];
                        std::uint32_t gbuf_n = 0u;
                        if (*GuestPtr<std::uint32_t>(0x513acc8ULL) == 2u && model_res != nullptr &&
                            (model_res[0x248] & 4u) != 0u) {
                            gbuf_b[gbuf_n++] = {4u, 5u, 1u};
                            gbuf_b[gbuf_n++] = {4u, 5u, 4u};
                        } else {
                            gbuf_b[gbuf_n++] = {4u, 5u, 5u};
                        }
                        ModelEmitBundle gbuf_bundle = bundle;
                        gbuf_bundle.p38_vis_lo &= ~skin_gbuf_res.clear_vis_lo;
                        gbuf_bundle.p40_vis_hi &= ~skin_gbuf_res.clear_vis_hi;
                        alignas(16) u8 local_ep_gbuf[0xb0];
                        std::memcpy(local_ep_gbuf, emit_params, sizeof(local_ep_gbuf));
                        local_ep_gbuf[0x07] = 0u; // Force SingleModelDraw_Op3 (honors vis_lo/hi)
                        gbuf_bundle.p10_emit_params = local_ep_gbuf;
                        emit_buckets_with(gbuf_b, gbuf_n, final_bias, gbuf_bundle);
                    } else if (*GuestPtr<std::uint32_t>(0x513acc8ULL) == 2u &&
                               model_res != nullptr && (model_res[0x248] & 4u) != 0u) {
                        buckets[n++] = {4u, 5u, 1u};
                        buckets[n++] = {4u, 5u, 4u};
                    } else {
                        buckets[n++] = {4u, 5u, 5u};
                    }
                }
                buckets[n++] = {5u, 5u, 8u};
                if (pass_ctx[0x52e] != 0u && model_res != nullptr && model_res[0x253] != 0u &&
                    *GuestPtr<u8>(0x513acc4ULL) != 0u) {
                    buckets[n++] = {9u, 6u, 5u};
                    buckets[n++] = {0x0au, 6u, 8u};
                }
                if (model_res != nullptr && model_res[0x258] != 0u) {
                    buckets[n++] = {0x1du, 0u, 0x40u};
                }
                if (model_res != nullptr && model_res[0x25b] != 0u) {
                    buckets[n++] = {6u, 5u, 0x80u};
                }
                buckets[n++] = {0x25u, 0u, 2u};
            } else if (layer == 0x24u) {
                buckets[0] = {0x21u, 8u, 0xffu};
                buckets[1] = {0x24u, 0u, 0xffu};
                n = 2u;
            } else if (emit_params[0x09] != 0u) {
                const ModelEmitBucket b_pre{layer, 1u, 0xffu};
                emit_buckets(&b_pre, 1u, depth_bias + 0.5f);
                buckets[0] = {layer, 0u, 0xffu};
                n = 1u;
                final_bias = depth_bias - 0.5f;
            } else {
                buckets[0] = {layer, 0u, 0xffu};
                n = 1u;
            }
        } else {
            if (layer == 2u) {
                buckets[0] = {(pass_id == 0x35u) ? 0x1cu : 2u, 0u, 0xc5u};
                buckets[1] = {0x1cu, 0u, 8u};
                buckets[2] = {0x25u, 0u, 2u};
                n = 3u;
            } else {
                buckets[0] = {layer, 0u, 0xffu};
                n = 1u;
            }
        }

        emit_buckets(buckets, n, final_bias);

        if (pass_ctx[0x52d] != 0u && (flags2[1] != 0u || emit_params[0x06] != 0u) &&
            layer != 0x18u && layer != 0x1du) {
            const ModelEmitBucket b_vel{0x2fu, 7u, 0xffu};
            Vulkan::GpuSkinVelCollectResult skin_vel_res{};
            if (Vulkan::IsGpuSkinVelMdiActiveGlobal() && pass_id == 0x3eu &&
                model_res != nullptr) [[unlikely]] {
                const std::uint32_t vel_view_idx =
                    *reinterpret_cast<const std::uint32_t*>(pass_ctx + 0x110);
                if (vel_view_idx == 0u) {
                    const std::uint64_t vel_disp_lo =
                        draw_param_src
                            ? *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd0)
                            : ~0ULL;
                    const std::uint64_t vel_disp_hi =
                        draw_param_src
                            ? *reinterpret_cast<const std::uint64_t*>(draw_param_src + 0xd8)
                            : ~0ULL;
                    const std::uint32_t vel_req_lod =
                        emit_params ? *reinterpret_cast<const std::uint32_t*>(emit_params + 0x00)
                                    : 0u;
                    const std::uint64_t vel_cloth_vtbl =
                        static_cast<std::uint64_t>(ResolveVma(0x52f54b0ULL));
                    const u8* const vel_render_sys = *GuestPtr<const u8*>(0x5540dd8ULL);
                    const bool allow_vel_mixed_skip =
                        (emit_params != nullptr && vel_render_sys != nullptr &&
                         vel_render_sys[0x78c2] == 0u);
                    skin_vel_res = Vulkan::CollectGpuSkinningVelGlobal(
                        obj, model_res, skin_cache, emit_params, draw_param_src, vel_cloth_vtbl,
                        layer, vel_disp_lo, vel_disp_hi, vis_lo, vis_hi, vel_req_lod,
                        allow_vel_mixed_skip);
                }
            }
            const Vulkan::GpuSkinVelSkipApplyOut skip_vel = Vulkan::ApplySkinVelSelectiveSkip(
                bundle.p38_vis_lo, bundle.p40_vis_hi, skin_vel_res);
            if (!skip_vel.skip_entire) {
                if (skip_vel.partial_mask) {
                    ModelEmitBundle vel_bundle = bundle;
                    vel_bundle.p38_vis_lo = skip_vel.remaining_vis_lo;
                    vel_bundle.p40_vis_hi = skip_vel.remaining_vis_hi;
                    alignas(16) u8 local_ep_vel[0xb0];
                    std::memcpy(local_ep_vel, emit_params, sizeof(local_ep_vel));
                    local_ep_vel[0x07] = 0u; // Force SingleModelDraw_Op3 (honors vis_lo/hi)
                    vel_bundle.p10_emit_params = local_ep_vel;
                    emit_buckets_with(&b_vel, 1u, depth_bias, vel_bundle);
                } else {
                    emit_buckets(&b_vel, 1u, depth_bias);
                }
            }
        }
        return;
    }

    if (pass_id == 0x3du) {
        if (layer == 2u) {
            const ModelEmitBucket b_csm{2u, 1u, 0x85u};
            emit_buckets(&b_csm, 1u, depth_bias);
        }
        return;
    }

    if (pass_id >= 1u && pass_id <= 0x34u && layer != 0x24u) {
        const ModelEmitBucket b_sh{layer, 2u, 0x87u};
        emit_buckets(&b_sh, 1u, depth_bias);
    }
}

// ============================================================================
// Batch 17 — LightEnvTable_FindOrInsert (`0x022193d0`, 360 B, 430 calls/f)
//          & SfxParticleMesh_Draw       (`0x028ec760`, 3,015 B, 0.46 ms / 75c)
// ============================================================================

// [60] 0x022193d0 (360 B) — LightEnvTable_FindOrInsert
std::uint64_t PS4_SYSV_ABI GameEngine_LightEnvTable_FindOrInsert(u8* self, const u8* p0,
                                                                 const u8* p1, const u8* p2,
                                                                 const u8* p3, float f0,
                                                                 float f1) noexcept {
    if (self[0xa8] == 0u) {
        return 0ULL;
    }
    u8* const cur_worker = *GuestTlsSlot<u8*>(0x53e4658ULL);
    const std::uint32_t wid = *reinterpret_cast<const std::uint32_t*>(cur_worker + 0xa0);
    auto& count_ref = *reinterpret_cast<std::uint32_t*>(self + static_cast<std::size_t>(wid) * 4u + 0x48u);
    const std::uint32_t count = count_ref;
    u8* const base = *reinterpret_cast<u8**>(self + static_cast<std::size_t>(wid) * 8u + 0x08u);

    const std::uint64_t k0 = *reinterpret_cast<const std::uint64_t*>(p0);
    const std::uint64_t k1 = *reinterpret_cast<const std::uint64_t*>(p1);
    const std::uint64_t k2 = *reinterpret_cast<const std::uint64_t*>(p2);
    const std::uint64_t k3 = *reinterpret_cast<const std::uint64_t*>(p3);

    for (std::uint32_t i = 0u; i < count; ++i) {
        const u8* const e = base + static_cast<std::size_t>(i) * 0x30u;
        if (*reinterpret_cast<const std::uint64_t*>(e + 0x08) == k0 &&
            *reinterpret_cast<const std::uint64_t*>(e + 0x10) == k1 &&
            *reinterpret_cast<const float*>(e + 0x28) == f0 &&
            *reinterpret_cast<const std::uint64_t*>(e + 0x18) == k2 &&
            *reinterpret_cast<const std::uint64_t*>(e + 0x20) == k3 &&
            *reinterpret_cast<const float*>(e + 0x2c) == f1) {
            return (static_cast<std::uint64_t>(i) << 32u) | static_cast<std::uint64_t>(wid);
        }
    }

    u8* const dst = base + static_cast<std::size_t>(count) * 0x30u;
    *reinterpret_cast<std::uint64_t*>(dst + 0x08) = k0;
    *reinterpret_cast<std::uint64_t*>(dst + 0x10) = k1;
    *reinterpret_cast<float*>(dst + 0x28) = f0;
    *reinterpret_cast<std::uint64_t*>(dst + 0x18) = k2;
    *reinterpret_cast<std::uint64_t*>(dst + 0x20) = k3;
    *reinterpret_cast<float*>(dst + 0x2c) = f1;
    count_ref = count + 1u;
    return (static_cast<std::uint64_t>(count) << 32u) | static_cast<std::uint64_t>(wid);
}

// [61] 0x028ec760 (3,015 B) — SfxParticleMesh_Draw (`sfx@0x28ec760`, 0.46 ms / 75c)
// Uses stack-backed sort-key buffer for <= 1024 particles in Mode 2 (eliminating
// heap alloc/free vcalls on every sorted particle emitter) and emits 1/8-sampled
// Cmd294XRay attribution of inner setup / alloc / fill / sort / submit sub-phases.
void PS4_SYSV_ABI GameEngine_SfxParticleMesh_Draw(u8* self, u8* sfx_ctx, u8* draw_item,
                                                  void* user_data) noexcept {
    if (draw_item == nullptr) {
        return;
    }
    if (*reinterpret_cast<const std::uint32_t*>(draw_item + 0xa0) == 0u) {
        return;
    }

    void* const arg_20 = *reinterpret_cast<void**>(sfx_ctx + 0x20);
    void* const arg_28 = *reinterpret_cast<void**>(sfx_ctx + 0x28);
    u8* const arg_08 = *reinterpret_cast<u8**>(sfx_ctx + 0x08);
    void* const arg_10 = *reinterpret_cast<void**>(sfx_ctx + 0x10);
    u8* const desc = *reinterpret_cast<u8**>(self + 0x08);
    const std::uint32_t f58 = *reinterpret_cast<const std::uint32_t*>(self + 0x58);

    if (f58 != 0u) {
        const u8* const p00 = *reinterpret_cast<const u8* const*>(draw_item + 0x00);
        const u8* const p58 = *reinterpret_cast<const u8* const*>(p00 + 0x58);
        if (0.0f >= *reinterpret_cast<const float*>(p58 + 0x1c)) {
            return;
        }
    }
    if (*reinterpret_cast<const std::uint32_t*>(sfx_ctx + 0x18) !=
        *reinterpret_cast<const std::uint32_t*>(arg_08 + 0x08)) {
        return;
    }

    const bool opt = NativeOptActive();
    const bool xray =
        opt && Cmd294XRayEnabled() &&
        ((((reinterpret_cast<std::uintptr_t>(draw_item) >> 4u) ^
           g_cmd294_seed.load(std::memory_order_relaxed)) &
          7u) == 0u);
    const std::uint64_t ts_setup0 = xray ? __rdtsc() : 0ULL;

    const u8* const p00 = *reinterpret_cast<const u8* const*>(draw_item + 0x00);
    const u8* const p58 = *reinterpret_cast<const u8* const*>(p00 + 0x58);
    void* const p50 = *reinterpret_cast<void* const*>(p58 + 0x50);

    using VoidCtxFn = void(PS4_SYSV_ABI*)(void*);
    using VoidCtxPtrFn = void(PS4_SYSV_ABI*)(void*, void*);
    using BoolCtxPtrFn = std::uint8_t(PS4_SYSV_ABI*)(void*, void*);
    using SetShaderFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t, const float*,
                                            void*);
    using SetU32PtrFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, void*);
    using SetPtrPtrFn = void(PS4_SYSV_ABI*)(void*, const void*, void*);

    {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<VoidCtxFn>(vt[0x60 / 8])(sfx_ctx);
    }

    std::uint32_t shader_id = *reinterpret_cast<const std::uint32_t*>(self + 0x50);
    if (*reinterpret_cast<const std::uint32_t*>(desc + 0x2c4) != 0u) {
        auto* const vt1 = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<VoidCtxPtrFn>(vt1[0xc0 / 8])(sfx_ctx, arg_10);
        auto* const vt2 = *reinterpret_cast<void** const*>(sfx_ctx);
        if (reinterpret_cast<BoolCtxPtrFn>(vt2[0x50 / 8])(sfx_ctx, arg_10) == 0u) {
            shader_id = *reinterpret_cast<const std::uint32_t*>(self + 0x54);
        }
    }

    {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        const float f1c = *reinterpret_cast<const float*>(draw_item + 0x1c);
        reinterpret_cast<SetShaderFn>(vt[0x98 / 8])(
            sfx_ctx, shader_id, *reinterpret_cast<const std::uint32_t*>(desc + 0x2b8), &f1c,
            draw_item);
    }

    // View-Projection = transpose(M[+0x70..+0xa0] * M[+0xb0..+0xe0]).
    {
        const __m128 b0 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0xb0));
        const __m128 b1 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0xc0));
        const __m128 b2 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0xd0));
        const __m128 b3 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0xe0));

        auto mul_row = [b0, b1, b2, b3](const float* r) noexcept -> __m128 {
            const __m128 v = _mm_loadu_ps(r);
            const __m128 p0 = _mm_mul_ps(_mm_shuffle_ps(v, v, 0x00), b0);
            const __m128 p1 = _mm_mul_ps(_mm_shuffle_ps(v, v, 0x55), b1);
            const __m128 p2 = _mm_mul_ps(_mm_shuffle_ps(v, v, 0xaa), b2);
            const __m128 p3 = _mm_mul_ps(_mm_shuffle_ps(v, v, 0xff), b3);
            return _mm_add_ps(_mm_add_ps(p0, p2), _mm_add_ps(p1, p3));
        };

        __m128 r0 = mul_row(reinterpret_cast<const float*>(sfx_ctx + 0x70));
        __m128 r1 = mul_row(reinterpret_cast<const float*>(sfx_ctx + 0x80));
        __m128 r2 = mul_row(reinterpret_cast<const float*>(sfx_ctx + 0x90));
        __m128 r3 = mul_row(reinterpret_cast<const float*>(sfx_ctx + 0xa0));
        _MM_TRANSPOSE4_PS(r0, r1, r2, r3);

        alignas(16) __m128 vp_t[4] = {r0, r1, r2, r3};
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<VoidCtxPtrFn>(vt[0x10 / 8])(sfx_ctx, vp_t);
    }

    {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<VoidCtxPtrFn>(vt[0x28 / 8])(sfx_ctx, *reinterpret_cast<void**>(self + 0x40));
    }
    if (void* const p48 = *reinterpret_cast<void**>(self + 0x48)) {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<VoidCtxPtrFn>(vt[0x30 / 8])(sfx_ctx, p48);
    }
    {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<SetU32PtrFn>(vt[0xc8 / 8])(
            sfx_ctx, *reinterpret_cast<const std::uint32_t*>(desc + 0x2b4), arg_08);
    }
    {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<SetU32PtrFn>(vt[0x68 / 8])(sfx_ctx, f58, arg_08);
    }

    const u8 use_gpu_inst = *GuestPtr<u8>(0x56ccf90ULL);
    if (use_gpu_inst != 0u) {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        if (p50 != nullptr) {
            reinterpret_cast<SetPtrPtrFn>(vt[0xe0 / 8])(sfx_ctx, p50, sfx_ctx + 0x60);
        } else {
            alignas(8) const float def_e8[4] = {0.0f, 0.0f, 3.4028234663852886e+38f, 0.0f};
            reinterpret_cast<SetPtrPtrFn>(vt[0xe0 / 8])(sfx_ctx, def_e8, sfx_ctx + 0x60);
        }
    }
    {
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<VoidCtxFn>(vt[0x108 / 8])(sfx_ctx);
    }

    if (xray) [[unlikely]] {
        const std::uint64_t ts_setup1 = __rdtsc();
        if (ts_setup1 >= ts_setup0) {
            RecordCmd294SampleRaw((0x05ULL << 56u) | 0x028ec001ULL, (ts_setup1 - ts_setup0) << 3u,
                                  8ULL);
        }
    }

    using SfxAllocBufFn = std::uint8_t(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t,
                                                      std::uint32_t, std::uint32_t, void**, void**,
                                                      std::uint32_t);
    using SfxSubmitDrawFn = void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t,
                                                std::uint32_t, std::uint32_t, void**, void**);

    if (use_gpu_inst != 0u) {
        const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(draw_item + 0xa0);
        const bool do_sort = (*reinterpret_cast<const std::uint32_t*>(desc + 0x54) != 0u);
        const std::uint32_t sorted_count = do_sort ? count : 0u;
        void* idx_buf = nullptr;
        void* vtx_buf = nullptr;

        const std::uint64_t ta0 = xray ? __rdtsc() : 0ULL;
        const std::uint8_t ok = ResolveFn<SfxAllocBufFn>(0x028f89a0ULL)(
            arg_20, arg_28, 8u, sorted_count, count, 0x60u, &idx_buf, &vtx_buf, 4u);
        if (xray) [[unlikely]] {
            const std::uint64_t ta1 = __rdtsc();
            if (ta1 >= ta0) {
                RecordCmd294SampleRaw((0x05ULL << 56u) | 0x028f89a0ULL, (ta1 - ta0) << 3u, 8ULL);
            }
        }
        if (ok == 0u) {
            return;
        }

        {
            using FillInstFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*);
            const std::uint64_t tf0 = xray ? __rdtsc() : 0ULL;
            ResolveFn<FillInstFn>(0x02a926e0ULL)(self, vtx_buf, draw_item, user_data,
                                                 sfx_ctx + 0x30);
            if (xray) [[unlikely]] {
                const std::uint64_t tf1 = __rdtsc();
                if (tf1 >= tf0) {
                    RecordCmd294SampleRaw((0x05ULL << 56u) | 0x02a926e0ULL, (tf1 - tf0) << 3u,
                                          8ULL);
                }
            }
        }

        if (do_sort) {
            const std::uint64_t ts0 = xray ? __rdtsc() : 0ULL;
            const std::uint32_t n_sort = *reinterpret_cast<const std::uint32_t*>(draw_item + 0xa0);
            u8* const alloc_obj = *reinterpret_cast<u8**>(self + 0x10);
            alignas(16) std::uint32_t stack_keys[1024];
            std::uint32_t* keys = nullptr;
            bool heap_keys = false;
            if (opt && n_sort <= 1024u) {
                keys = stack_keys;
            } else {
                const std::uint32_t alloc_bytes = (n_sort * 4u + 15u) & ~15u;
                using HeapAllocFn = void*(PS4_SYSV_ABI*)(void*, std::uint32_t, std::uint32_t);
                auto* const avt = *reinterpret_cast<void** const*>(alloc_obj);
                keys = static_cast<std::uint32_t*>(
                    reinterpret_cast<HeapAllocFn>(avt[0x58 / 8])(alloc_obj, alloc_bytes, 16u));
                heap_keys = (keys != nullptr);
            }

            if (keys != nullptr) {
                const __m128 a0 = _mm_loadu_ps(reinterpret_cast<const float*>(draw_item + 0x70));
                const __m128 a1 = _mm_loadu_ps(reinterpret_cast<const float*>(draw_item + 0x80));
                const __m128 a2 = _mm_loadu_ps(reinterpret_cast<const float*>(draw_item + 0x90));
                const __m128 v0 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0x70));
                const __m128 v1 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0x80));
                const __m128 v2 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0x90));
                const __m128 v3 = _mm_loadu_ps(reinterpret_cast<const float*>(sfx_ctx + 0xa0));

                __m128 r0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a0, a0, 0x00), v0),
                                                  _mm_mul_ps(_mm_shuffle_ps(a2, a2, 0x00), v2)),
                                       _mm_mul_ps(_mm_shuffle_ps(a1, a1, 0x00), v1));
                __m128 r1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a0, a0, 0x55), v0),
                                                  _mm_mul_ps(_mm_shuffle_ps(a2, a2, 0x55), v2)),
                                       _mm_mul_ps(_mm_shuffle_ps(a1, a1, 0x55), v1));
                __m128 r2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a0, a0, 0xaa), v0),
                                                  _mm_mul_ps(_mm_shuffle_ps(a2, a2, 0xaa), v2)),
                                       _mm_mul_ps(_mm_shuffle_ps(a1, a1, 0xaa), v1));
                __m128 r3 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a0, a0, 0xff), v0),
                                                  _mm_mul_ps(_mm_shuffle_ps(a2, a2, 0xff), v2)),
                                       _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a1, a1, 0xff), v1), v3));
                _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
                alignas(16) __m128 mat3x4[3] = {r0, r1, r2};

                // Transform emitter AABB [draw_item+0x20, +0x30] by view matrix V.
                const __m128 vzero = _mm_setzero_ps();
                const __m128 vmask_xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
                const __m128 vw_one = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
                const __m128 mn_raw = _mm_loadu_ps(reinterpret_cast<const float*>(draw_item + 0x20));
                const __m128 mx_raw = _mm_loadu_ps(reinterpret_cast<const float*>(draw_item + 0x30));
                const __m128 mn = _mm_or_ps(_mm_and_ps(mn_raw, vmask_xyz), vw_one);
                const __m128 ext = _mm_sub_ps(mx_raw, mn_raw);

                const __m128 dx = _mm_mul_ps(v0, _mm_shuffle_ps(ext, ext, 0x00));
                const __m128 dy = _mm_mul_ps(v1, _mm_shuffle_ps(ext, ext, 0x55));
                const __m128 dz = _mm_mul_ps(v2, _mm_shuffle_ps(ext, ext, 0xaa));
                const __m128 base = _mm_add_ps(
                    _mm_add_ps(_mm_mul_ps(v0, _mm_shuffle_ps(mn, mn, 0x00)),
                               _mm_mul_ps(v1, _mm_shuffle_ps(mn, mn, 0x55))),
                    _mm_add_ps(_mm_mul_ps(v2, _mm_shuffle_ps(mn, mn, 0xaa)), v3));
                const __m128 base_w1 = _mm_or_ps(_mm_and_ps(base, vmask_xyz), vw_one);
                const __m128 neg_sum = _mm_add_ps(
                    _mm_add_ps(_mm_min_ps(dx, vzero), _mm_min_ps(dy, vzero)),
                    _mm_min_ps(dz, vzero));
                const __m128 pos_sum = _mm_add_ps(
                    _mm_add_ps(_mm_max_ps(dx, vzero), _mm_max_ps(dy, vzero)),
                    _mm_max_ps(dz, vzero));
                alignas(16) __m128 view_aabb[2] = {
                    _mm_or_ps(_mm_and_ps(_mm_min_ps(base_w1, _mm_add_ps(base, neg_sum)), vmask_xyz),
                              vw_one),
                    _mm_or_ps(_mm_and_ps(_mm_max_ps(base_w1, _mm_add_ps(base, pos_sum)), vmask_xyz),
                              vw_one),
                };

                using SortSimdFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, void*, void*, void*,
                                                       const void*, const void*);
                ResolveFn<SortSimdFn>(0x028d02c0ULL)(
                    keys, n_sort, *reinterpret_cast<void**>(draw_item + 0xb0),
                    *reinterpret_cast<void**>(draw_item + 0xb8),
                    *reinterpret_cast<void**>(draw_item + 0xc0), mat3x4, view_aabb);

                auto* const dst_idx = static_cast<std::uint16_t*>(idx_buf);
                for (std::uint32_t i = 0u; i < n_sort; ++i) {
                    dst_idx[i] = static_cast<std::uint16_t>(keys[i] >> 16u);
                }

                if (heap_keys) {
                    using HeapFreeFn = void(PS4_SYSV_ABI*)(void*, void*);
                    auto* const avt = *reinterpret_cast<void** const*>(alloc_obj);
                    reinterpret_cast<HeapFreeFn>(avt[0x70 / 8])(alloc_obj, keys);
                }
            } else {
                auto* const dst_idx = static_cast<std::uint16_t*>(idx_buf);
                for (std::uint32_t i = 0u; i < n_sort; ++i) {
                    dst_idx[i] = static_cast<std::uint16_t>(i);
                }
            }
            if (xray) [[unlikely]] {
                const std::uint64_t ts1 = __rdtsc();
                if (ts1 >= ts0) {
                    RecordCmd294SampleRaw((0x05ULL << 56u) | 0x028d02c0ULL, (ts1 - ts0) << 3u,
                                          8ULL);
                }
            }
        }

        const std::uint64_t td0 = xray ? __rdtsc() : 0ULL;
        ResolveFn<SfxSubmitDrawFn>(0x028f8a30ULL)(arg_20, arg_28, 8u, sorted_count, count, 0x60u,
                                                  &idx_buf, &vtx_buf);
        if (xray) [[unlikely]] {
            const std::uint64_t td1 = __rdtsc();
            if (td1 >= td0) {
                RecordCmd294SampleRaw((0x05ULL << 56u) | 0x028f8a30ULL, (td1 - td0) << 3u, 8ULL);
            }
        }
        return;
    }

    // Fallback CPU-expanded quad path (`*0x56ccf90 == 0`).
    alignas(16) __m128 quad_a[1]{};
    alignas(16) __m128 quad_b[3]{};
    if (*reinterpret_cast<void* const*>(self + 0x48) == nullptr &&
        *reinterpret_cast<const float*>(desc + 0x2c8) >= 0.0f) {
        alignas(16) __m128 tmp_a{};
        alignas(16) __m128 tmp_b[3]{};
        using GetQuadFn = void(PS4_SYSV_ABI*)(void*, std::uint32_t, void*, void*, void*);
        auto* const vt = *reinterpret_cast<void** const*>(sfx_ctx);
        reinterpret_cast<GetQuadFn>(vt[0xf8 / 8])(
            sfx_ctx, *reinterpret_cast<const std::uint32_t*>(desc + 0x2b8), &tmp_b[2], &tmp_a,
            &tmp_b[0]);
        quad_a[0] = tmp_a;
        quad_b[0] = tmp_b[0];
        quad_b[1] = tmp_b[1];
        quad_b[2] = tmp_b[2];
    }

    std::uint32_t idx_per_part = 0u;
    std::uint32_t prim_kind = 0u;
    using GetTopoFn = void(PS4_SYSV_ABI*)(std::uint32_t, std::uint32_t*, std::uint32_t*);
    const std::uint32_t vtx_per_part = *reinterpret_cast<const std::uint32_t*>(desc + 0x294);
    ResolveFn<GetTopoFn>(0x02879d90ULL)(vtx_per_part, &idx_per_part, &prim_kind);

    const std::uint32_t pcount = *reinterpret_cast<const std::uint32_t*>(draw_item + 0xa0);
    const std::uint32_t total_idx = idx_per_part * pcount;
    const std::uint32_t total_vtx = vtx_per_part * pcount;
    void* idx_buf = nullptr;
    void* vtx_buf = nullptr;
    if (ResolveFn<SfxAllocBufFn>(0x028f89a0ULL)(arg_20, arg_28, prim_kind, total_idx, total_vtx,
                                                0x38u, &idx_buf, &vtx_buf,
                                                vtx_per_part << 2u) == 0u) {
        return;
    }

    using FillQuadFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, const void*,
                                           const void*);
    ResolveFn<FillQuadFn>(0x02a91160ULL)(self, vtx_buf, draw_item, user_data, sfx_ctx + 0x30,
                                         quad_a, quad_b);
    if (p50 != nullptr) {
        using PostQuadFn =
            void(PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t, void*, void*);
        ResolveFn<PostQuadFn>(0x028ead30ULL)(static_cast<u8*>(vtx_buf) + 0x18, vtx_buf, total_vtx,
                                             0x38u, p50, sfx_ctx + 0x30);
    }

    const bool is_tri_kind = (prim_kind <= 5u && (((0x34u >> prim_kind) & 1u) != 0u));
    if (*reinterpret_cast<const std::uint32_t*>(desc + 0x54) != 0u) {
        using BuildSortIdxFn = void(PS4_SYSV_ABI*)(void*, void*, void*, void*, void*);
        ResolveFn<BuildSortIdxFn>(is_tri_kind ? 0x02a934f0ULL : 0x02a930b0ULL)(
            self, idx_buf, draw_item, sfx_ctx + 0x70, *reinterpret_cast<void**>(self + 0x10));
    } else {
        using BuildIdxFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
        ResolveFn<BuildIdxFn>(is_tri_kind ? 0x02a92ed0ULL : 0x02a92e10ULL)(self, idx_buf,
                                                                           draw_item);
    }

    ResolveFn<SfxSubmitDrawFn>(0x028f8a30ULL)(arg_20, arg_28, prim_kind, total_idx, total_vtx,
                                              0x38u, &idx_buf, &vtx_buf);
}

} // extern "C"

} // namespace BbGameEngine

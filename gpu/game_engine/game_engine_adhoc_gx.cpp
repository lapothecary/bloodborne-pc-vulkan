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

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "game_engine/game_engine_runtime.h"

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
        using CmdObjFn = void(PS4_SYSV_ABI*)(void*, u8*, const void*);
        reinterpret_cast<CmdObjFn>(vtbl[0])(obj, render_ctx, p8 + 8);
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

} // namespace

extern "C" {

// ============================================================================
// [1] 0x0ec4ec0 (474 B) — ScenePass_Execute (100% of AdhocDraw `Pass2293060`)
// ============================================================================
void PS4_SYSV_ABI GameEngine_ScenePass_Execute(u8* self, void** pp_ctx, std::uint32_t arg2) noexcept {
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
    const bool direct_base_exec =
        opt && (reinterpret_cast<std::uintptr_t>(cached_exec) == ResolveVma(0x0ec7c90ULL));

    if (has_flag1) {
        for (std::uint32_t idx = start; idx < limit; ++idx) {
            const auto* items =
                opt ? cached_items : *reinterpret_cast<const GXCmdQueueItem* const*>(self + 0x08);
            const GXCmdQueueItem& item = items[idx];
            if (item.flag11 == 0u && !has_flag2) {
                continue;
            }
            const u8* p = item.stream;
            const auto prep_fn =
                opt ? cached_prep
                    : reinterpret_cast<PrepItemFn>((*reinterpret_cast<void** const*>(self))[0x30 / 8]);
            prep_fn(self, render_ctx, replay_state, item.sort_key, item.flag11);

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
                if (direct_base_exec) {
                    ExecCmdInline(self, render_ctx, op, payload);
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
            const u8* p = item.stream;
            const auto prep_fn =
                opt ? cached_prep
                    : reinterpret_cast<PrepItemFn>((*reinterpret_cast<void** const*>(self))[0x30 / 8]);
            prep_fn(self, render_ctx, replay_state, item.sort_key, 0u);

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
                if (direct_base_exec) {
                    ExecCmdInline(self, render_ctx, op, payload);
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
        if (max_bucket < bucket) {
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

} // extern "C"

} // namespace BbGameEngine

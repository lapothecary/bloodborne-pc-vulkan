// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_gfx_loc.cpp
//
// Module 02 (`02_GraphicsAndLocation`) — Stage 2 Batch 1 (12 functions, 3,098 B):
//   Exact 1:1 C++20 decompilation of `SprjFD4LocationStep::STEP_Update` and
//   `SprjGraphicsStep::STEP_Update` plus their immediate dispatch trees, with
//   Mode 2 native optimizations (inline chunked queue draining, lockless
//   capacity fast-path in `GXDeferredQueue_FlushAll`, dead `ret` elision &
//   list-sentinel hoisting in `GXEnvManager_Update`) and 1/64-frame sampled
//   per-callee microsecond telemetry (`Stage2XRay`) to guide Stage 2 Batch 2.
// ============================================================================

#include "game_engine/game_engine_gfx_loc.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

#include "bbport_frame_rate.h"
#include "game_engine/game_engine_runtime.h"
#include "shim/bbport_cheats.h"

namespace BbGameEngine {

namespace {

constexpr std::uintptr_t kVmaSingletonLocation  = 0x5540078ULL;
constexpr std::uintptr_t kVmaSingletonRendMan   = 0x5540298ULL;
constexpr std::uintptr_t kVmaSingletonGfxMan    = 0x5540190ULL;
constexpr std::uintptr_t kVmaSingletonGfxMan2   = 0x5540370ULL;
constexpr std::uintptr_t kVmaSingletonGxDev     = 0x5540dd8ULL;
constexpr std::uintptr_t kVmaSingletonGfx070    = 0x5540070ULL;
constexpr std::uintptr_t kVmaFallbackCameraDc8  = 0x5540dc8ULL;
constexpr std::uintptr_t kVmaSkinUpdaterGlobal  = 0x56a6cf0ULL;
constexpr std::uintptr_t kVmaVtblLocHkaPose     = 0x53a15c0ULL;
constexpr std::uintptr_t kVmaVtblLocNode0eb0    = 0x53a0eb0ULL;
constexpr std::uintptr_t kVmaVtblLocSkin1500    = 0x53a1500ULL;
constexpr std::uintptr_t kVmaVtblLocRagdoll14a0 = 0x53a14a0ULL;
constexpr std::uintptr_t kVmaVtblLocWorldMul1770 = 0x53a1770ULL;
constexpr std::uintptr_t kVmaTlsFreeAllocGot    = 0x53e44a8ULL;
constexpr std::uintptr_t kVmaTlsScratchHeapGot  = 0x53e4568ULL;

constexpr std::uintptr_t kVmaStrFD4SingletonH   = 0x493b369ULL;
constexpr std::uintptr_t kVmaStrSingletonMsg    = 0x493b3bdULL;
constexpr std::uintptr_t kVmaStrLocationName    = 0x493aafbULL;
constexpr std::uintptr_t kVmaStrRendManName     = 0x493b1e1ULL;
constexpr std::uintptr_t kVmaStrInvalidUnref    = 0x4940331ULL;
constexpr std::uintptr_t kVmaStrDLNewCpp        = 0x493bac3ULL;
constexpr std::uintptr_t kVmaStrHeapNotFound    = 0x4940207ULL;
constexpr std::uintptr_t kVmaStrIncompatHeap    = 0x4737dc0ULL;

using LogErr4Fn    = void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*);
using LogErr3Fn    = void (PS4_SYSV_ABI*)(const void*, int, const void*);
using FindHeapFn   = void* (PS4_SYSV_ABI*)(void*);
using VtblDtorFn   = void (PS4_SYSV_ABI*)(void*);
using VtblFreeFn   = void (PS4_SYSV_ABI*)(void*, void*);
using VtblUpdateFn = void (PS4_SYSV_ABI*)(void*, void*);
using VtblBoolFn   = std::uint8_t (PS4_SYSV_ABI*)(void*);
using VtblFloatFn  = void (PS4_SYSV_ABI*)(void*, float);
using VtblLockFn   = void (PS4_SYSV_ABI*)(void*, std::uint32_t);
using VtblUnlockFn = void (PS4_SYSV_ABI*)(void*);

// 1/64-frame sampled accumulators (written on T0, consumed atomically every ~15 s).
struct Stage2XRayState {
    std::atomic<std::uint64_t> loc_samples{0};
    std::atomic<std::uint64_t> loc_q1_ns{0};
    std::atomic<std::uint64_t> loc_q1_items{0};
    std::atomic<std::uint64_t> loc_q1_hot_vtable{0};
    struct AtomicVtblBucket {
        std::atomic<std::uint64_t> vtable{0};
        std::atomic<std::uint64_t> items{0};
        std::atomic<std::uint64_t> ns{0};
    };
    AtomicVtblBucket loc_q1_vtbls[Stage2XRaySnapshot::kMaxLocVtbls]{};
    std::atomic<std::uint64_t> loc_bones_tot{0};
    std::atomic<std::uint64_t> loc_bones_dirty{0};
    std::atomic<std::uint64_t> loc_eb0_parent_vtbl{0};
    std::atomic<std::uint64_t> loc_rag_parent_vtbl{0};
    std::atomic<std::uint64_t> loc_rag_ext_ns{0};
    std::atomic<std::uint64_t> loc_rag_sync_ns{0};
    std::atomic<std::uint64_t> loc_q2_ns{0};
    std::atomic<std::uint64_t> loc_q2_items{0};
    std::atomic<std::uint64_t> loc_q2_hot_vtable{0};

    std::atomic<std::uint64_t> gfx_samples{0};
    std::atomic<std::uint64_t> gfx_timer_ns{0};
    std::atomic<std::uint64_t> gfx_gparam_ns{0};
    std::atomic<std::uint64_t> gfx_env10_ns{0};
    std::atomic<std::uint64_t> gfx_l22e0_ns{0};
    std::atomic<std::uint64_t> gfx_l22e0_cnt{0};
    std::atomic<std::uint64_t> gfx_le92a_ns{0};
    std::atomic<std::uint64_t> gfx_le92a_cnt{0};
    std::atomic<std::uint64_t> gfx_s222d_ns{0};
    std::atomic<std::uint64_t> gfx_le720_ns{0};
    std::atomic<std::uint64_t> gfx_le720_cnt{0};
    std::atomic<std::uint64_t> gfx_s226a_ns{0};
    std::atomic<std::uint64_t> gfx_defq_ns{0};
    std::atomic<std::uint64_t> gfx_defq_skips{0};
    std::atomic<std::uint64_t> gfx_sub1018_ns{0};
    std::atomic<std::uint64_t> gfx_sub1062_ns{0};
    std::atomic<std::uint64_t> gfx_sub231c_ns{0};
    std::atomic<std::uint64_t> gfx_list1da2_ns{0};
    std::atomic<std::uint64_t> gfx_list1da2_cnt{0};
    std::atomic<std::uint64_t> gfx_m2_list_ns{0};
    std::atomic<std::uint64_t> gfx_m2_list_cnt{0};
    std::atomic<std::uint64_t> gfx_m2_1f6e_ns{0};
    std::atomic<std::uint64_t> gfx_m2_vt40_ns{0};
    std::atomic<std::uint64_t> gfx_m2_vt40_vtable{0};

    std::uint64_t loc_tick = 0;
    std::uint64_t gfx_tick = 0;
    bool loc_sample_active = false;
    bool gfx_sample_active = false;
};

Stage2XRayState g_s2_xray{};

[[gnu::always_inline]] inline std::uint64_t VtableRelVma(const void* obj) noexcept {
    if (!obj) {
        return 0;
    }
    const std::uintptr_t vt = *reinterpret_cast<const std::uintptr_t*>(obj);
    return (vt >= g_ge_image_base) ? static_cast<std::uint64_t>(vt - g_ge_image_base)
                                     : static_cast<std::uint64_t>(vt);
}

/// Exact 1:1 `DLReferenceCountObject::Unref()` (`lock xadd [obj+0x08], -1`).
[[gnu::always_inline]] inline void UnrefRefCountObj(void* obj) noexcept {
    auto* bytes = static_cast<std::uint8_t*>(obj);
    auto* ref_ptr = reinterpret_cast<std::atomic<std::int32_t>*>(bytes + 0x08);
    const std::int32_t prev = ref_ptr->fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        auto* vtbl = *reinterpret_cast<void***>(obj);
        reinterpret_cast<VtblDtorFn>(vtbl[0])(obj);
    } else if (prev <= 0) {
        ResolveFn<LogErr3Fn>(0x20b55b0ULL)(nullptr, 0x3e, GuestPtr<void>(kVmaStrInvalidUnref));
    }
}

/// Slow chunk-retirement path shared by `LocQueue_Pop` (0x1d3d610) and `LocQueue_Clear` (0x1d3d410).
[[gnu::noinline]] void LocQueueRetireHeadChunk(std::uint8_t* q) noexcept {
    auto* cur_chunk = *reinterpret_cast<std::uint8_t**>(q + 0x28);
    auto* tail_chunk = *reinterpret_cast<std::uint8_t**>(q + 0x30);
    auto* next_chunk = *reinterpret_cast<std::uint8_t**>(cur_chunk + 0x08);

    if (tail_chunk == cur_chunk) {
        *reinterpret_cast<std::uint8_t**>(q + 0x30) = nullptr;
    }
    if (cur_chunk != nullptr) {
        if (cur_chunk[0] != 0) {
            *reinterpret_cast<std::uint8_t**>(cur_chunk + 0x08) =
                *reinterpret_cast<std::uint8_t**>(q + 0x40);
            *reinterpret_cast<std::uint8_t**>(q + 0x40) = cur_chunk;
        } else {
            auto* tls_blk = GuestTlsSlot<std::uint8_t>(kVmaTlsFreeAllocGot);
            void* alloc = *reinterpret_cast<void**>(tls_blk + 0x10);
            *reinterpret_cast<void**>(tls_blk + 0x10) = nullptr;
            if (!alloc) {
                alloc = ResolveFn<FindHeapFn>(0x207b720ULL)(cur_chunk);
                if (!alloc) {
                    ResolveFn<LogErr3Fn>(0x20b55b0ULL)(
                        GuestPtr<void>(kVmaStrDLNewCpp), 0x64,
                        GuestPtr<void>(kVmaStrHeapNotFound));
                }
            }
            if (alloc) {
                auto* vtbl = *reinterpret_cast<void***>(alloc);
                reinterpret_cast<VtblFreeFn>(vtbl[0x70 / 8])(alloc, cur_chunk);
            }
        }
    }

    *reinterpret_cast<std::uint8_t**>(q + 0x28) = nullptr;
    if (next_chunk != nullptr) {
        *reinterpret_cast<std::uint8_t**>(q + 0x28) = next_chunk;
        *reinterpret_cast<void***>(q + 0x08) = reinterpret_cast<void**>(next_chunk + 0x10);
        const std::uint32_t cap = *reinterpret_cast<const std::uint32_t*>(q + 0x48);
        const std::uint32_t last_idx = cap - 1u;
        *reinterpret_cast<void***>(q + 0x10) =
            reinterpret_cast<void**>(next_chunk + 0x10 + static_cast<std::size_t>(last_idx) * 8u);
    } else {
        *reinterpret_cast<void***>(q + 0x10) = nullptr;
        *reinterpret_cast<void***>(q + 0x08) = nullptr;
    }
}

/// Fast inline pop from `LocQueue` (`0x1d3d610`), identical semantics to PS4 ASM.
[[gnu::always_inline]] inline void* LocQueuePopInline(std::uint8_t* q) noexcept {
    auto** head = *reinterpret_cast<void***>(q + 0x08);
    if (head == *reinterpret_cast<void***>(q + 0x18)) {
        return nullptr;
    }
    void* item = *head;
    *head = nullptr;
    if (head != *reinterpret_cast<void***>(q + 0x10)) {
        *reinterpret_cast<void***>(q + 0x08) = head + 1;
    } else {
        LocQueueRetireHeadChunk(q);
    }
    return item;
}

/// Exact 1:1 `0x0e9fbd0`: `obj->f14 = max(obj->f10 + 1.0f, obj->f14)` (IEEE `vmaxss`).
[[gnu::always_inline]] inline void ClampMaxFloatInline(void* obj) noexcept {
    auto* bytes = static_cast<std::uint8_t*>(obj);
    const float v = *reinterpret_cast<const float*>(bytes + 0x10) + 1.0f;
    const float cur = *reinterpret_cast<const float*>(bytes + 0x14);
    const float res = _mm_cvtss_f32(_mm_max_ss(_mm_set_ss(v), _mm_set_ss(cur)));
    *reinterpret_cast<float*>(bytes + 0x14) = res;
}

/// Fast 3-lane dot product broadcast to all 4 lanes (replaces slow microcoded `vdpps`).
[[gnu::always_inline]] inline __m128 Dot3Broadcast(__m128 a, __m128 b) noexcept {
    const __m128 p = _mm_mul_ps(a, b);
    const __m128 px = _mm_shuffle_ps(p, p, _MM_SHUFFLE(0, 0, 0, 0));
    const __m128 py = _mm_shuffle_ps(p, p, _MM_SHUFFLE(1, 1, 1, 1));
    const __m128 pz = _mm_shuffle_ps(p, p, _MM_SHUFFLE(2, 2, 2, 2));
    return _mm_add_ps(_mm_add_ps(px, py), pz);
}

/// Exact `hkQsTransform::setMul(model[p], local[i])` using FMA3 without `vdpps`.
[[gnu::always_inline]] inline void SyncOneBoneFma(
    std::uint8_t* __restrict model_base,
    const std::uint8_t* __restrict local_base,
    const std::int16_t* __restrict parents,
    std::uint32_t* __restrict flags,
    int i,
    __m128 v_half) noexcept {
    const std::size_t dst_off = static_cast<std::size_t>(i) * 48u;
    const int p = static_cast<int>(parents[i]);
    if (p == -1) {
        const __m128 t0 = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off));
        const __m128 t1 = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off + 16u));
        const __m128 t2 = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off + 32u));
        _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off), t0);
        _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off + 16u), t1);
        _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off + 32u), t2);
    } else {
        const std::size_t par_off = static_cast<std::size_t>(p) * 48u;
        const __m128 par_pos = _mm_load_ps(reinterpret_cast<const float*>(model_base + par_off));
        const __m128 q1 = _mm_load_ps(reinterpret_cast<const float*>(model_base + par_off + 16u));
        const __m128 par_scl = _mm_load_ps(reinterpret_cast<const float*>(model_base + par_off + 32u));

        const __m128 loc_pos = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off));
        const __m128 q2 = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off + 16u));
        const __m128 loc_scl = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off + 32u));

        // 1. Position: par_pos + 2 * ((q1.w^2 - 0.5)*loc_pos + dot3(q1, loc_pos)*q1 + q1.w*cross(q1, loc_pos))
        const __m128 q1_w = _mm_shuffle_ps(q1, q1, 0xff);
        const __m128 q1_c9 = _mm_shuffle_ps(q1, q1, 0xc9);
        const __m128 v_c9 = _mm_shuffle_ps(loc_pos, loc_pos, 0xc9);
        const __m128 w2_half = _mm_fmsub_ps(q1_w, q1_w, v_half);
        const __m128 dot_qv = Dot3Broadcast(q1, loc_pos);
        __m128 acc = _mm_fmadd_ps(q1, dot_qv, _mm_mul_ps(loc_pos, w2_half));
        const __m128 cross_qv = _mm_shuffle_ps(
            _mm_fmsub_ps(q1, v_c9, _mm_mul_ps(q1_c9, loc_pos)),
            _mm_fmsub_ps(q1, v_c9, _mm_mul_ps(q1_c9, loc_pos)),
            0xc9);
        acc = _mm_fmadd_ps(q1_w, cross_qv, acc);
        const __m128 pos_out = _mm_add_ps(_mm_add_ps(acc, acc), par_pos);
        _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off), pos_out);

        // 2. Rotation: mulQuat(q1, q2)
        const __m128 q2_w = _mm_shuffle_ps(q2, q2, 0xff);
        const __m128 q2_c9 = _mm_shuffle_ps(q2, q2, 0xc9);
        const __m128 cross_raw = _mm_fmsub_ps(q1, q2_c9, _mm_mul_ps(q1_c9, q2));
        const __m128 cross_q12 = _mm_shuffle_ps(cross_raw, cross_raw, 0xc9);
        const __m128 xyz = _mm_fmadd_ps(q2_w, q1, _mm_fmadd_ps(q1_w, q2, cross_q12));
        const __m128 dot_q12 = Dot3Broadcast(q1, q2);
        const __m128 w_out = _mm_fmsub_ps(q1_w, q2_w, dot_q12);
        const __m128 rot_out = _mm_blend_ps(xyz, w_out, 0x8);
        _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off + 16u), rot_out);

        // 3. Scale: par_scl * loc_scl
        _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off + 32u),
                     _mm_mul_ps(par_scl, loc_scl));
    }
    flags[i] &= ~0x2u;
}

/// Mode 2 supercharged `hkaPose::syncModelSpace` (`0x06c4f20`): hoisted pointers,
/// AVX2 8-bone clean-span skipper (`vptest` + `tzcnt`), and FMA3 zero-`vdpps` math.
[[gnu::always_inline]] inline void HkaPoseSyncModelSpaceFast(void* pose, bool sample) noexcept {
    auto* self = static_cast<std::uint8_t*>(pose);
    if (self[0x38] != 0u) {
        return;
    }
    const auto* skel = *reinterpret_cast<const std::uint8_t* const*>(self);
    const int num_bones = *reinterpret_cast<const std::int32_t*>(skel + 0x30);
    if (num_bones <= 0) {
        self[0x38] = 1u;
        return;
    }

    const auto* parents = *reinterpret_cast<const std::int16_t* const*>(skel + 0x18);
    const auto* local_base = *reinterpret_cast<const std::uint8_t* const*>(self + 0x08);
    auto* model_base = *reinterpret_cast<std::uint8_t**>(self + 0x18);
    auto* flags = *reinterpret_cast<std::uint32_t**>(self + 0x28);
    const __m128 v_half = _mm_set1_ps(0.5f);
    const __m256i v_bit2 = _mm256_set1_epi32(2);

    std::uint64_t dirty_cnt = 0;
    int i = 0;
    for (; i + 8 <= num_bones; i += 8) {
        const __m256i f8 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(flags + i));
        if (_mm256_testz_si256(f8, v_bit2)) {
            continue;
        }
        // Shift bit 1 into the sign bit (bit 31) and extract an 8-bit dirty mask.
        unsigned mask = static_cast<unsigned>(
            _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_slli_epi32(f8, 30))));
        while (mask != 0u) {
            const int b = __builtin_ctz(mask);
            mask &= (mask - 1u);
            SyncOneBoneFma(model_base, local_base, parents, flags, i + b, v_half);
            ++dirty_cnt;
        }
    }
    for (; i < num_bones; ++i) {
        if ((flags[i] & 0x2u) != 0u) {
            SyncOneBoneFma(model_base, local_base, parents, flags, i, v_half);
            ++dirty_cnt;
        }
    }

    self[0x38] = 1u;
    if (sample) {
        g_s2_xray.loc_bones_tot.fetch_add(static_cast<std::uint64_t>(num_bones),
                                          std::memory_order_relaxed);
        g_s2_xray.loc_bones_dirty.fetch_add(dirty_cnt, std::memory_order_relaxed);
    }
}

/// Fast inline `hkQsTransform` -> 3x4 row-major matrix extractor (`0x1d38ca0`).
/// Replaces 4 nested Havok calls + 3x3x3x3 matmul + 3 stack copies + 24 scalar `vmovss`
/// ops per bone with pure in-register FMA3 + 3 SIMD vector stores.
[[gnu::always_inline]] inline std::uint32_t LocHkaPoseExtractMat3x4Fast(
    void* loc_pose, void* out_buf, std::uint32_t count, std::uint32_t start) noexcept {
    auto* pose = static_cast<std::uint8_t*>(loc_pose) + 0x38;
    HkaPoseSyncModelSpaceFast(pose, g_s2_xray.loc_sample_active);
    const auto* arr = pose + 0x18;
    const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(arr + 0x08);
    if (size <= start || count == 0u) {
        return 0u;
    }
    const std::uint32_t n = (size - start < count) ? (size - start) : count;
    const auto* qs_base = *reinterpret_cast<const float* const*>(arr) +
                          static_cast<std::size_t>(start) * 12u;
    auto* dst = static_cast<float*>(out_buf);

    for (std::uint32_t k = 0; k < n; ++k) {
        const float* p = qs_base + static_cast<std::size_t>(k) * 12u;
        const float tx = p[0], ty = p[1], tz = p[2];
        const float qx = p[4], qy = p[5], qz = p[6], qw = p[7];
        const float sx = p[8], sy = p[9], sz = p[10];

        const float x2 = qx + qx;
        const float y2 = qy + qy;
        const float z2 = qz + qz;
        const float xx = qx * x2;
        const float xy = qx * y2;
        const float xz = qx * z2;
        const float yy = qy * y2;
        const float yz = qy * z2;
        const float zz = qz * z2;
        const float wx = qw * x2;
        const float wy = qw * y2;
        const float wz = qw * z2;

        const __m128 row0 =
            _mm_setr_ps((1.0f - (yy + zz)) * sx, (xy - wz) * sy, (xz + wy) * sz, tx);
        const __m128 row1 =
            _mm_setr_ps((xy + wz) * sx, (1.0f - (xx + zz)) * sy, (yz - wx) * sz, ty);
        const __m128 row2 =
            _mm_setr_ps((xz - wy) * sx, (yz + wx) * sy, (1.0f - (xx + yy)) * sz, tz);

        float* out = dst + static_cast<std::size_t>(k) * 12u;
        _mm_storeu_ps(out + 0, row0);
        _mm_storeu_ps(out + 4, row1);
        _mm_storeu_ps(out + 8, row2);
    }
    return n;
}

/// Shared parent-update helper for `0x1d2d110` (`0x53a0eb0 +0x18`), `0x1d37340`
/// (`0x53a1500 +0x18`), and `0x1d36a90` (`0x53a14a0 +0x18`).
[[gnu::always_inline]] inline void UpdateLocParentInline(
    void* slot_addr, void* step_arg, bool opt) noexcept {
    if (!slot_addr) {
        return;
    }
    void* parent = *reinterpret_cast<void**>(slot_addr);
    if (!parent) {
        return;
    }
    auto* pb = static_cast<std::uint8_t*>(parent);
    const std::uint8_t flags = pb[0x0c];
    if ((flags & 0x01u) == 0u ||
        *reinterpret_cast<const std::uint32_t*>(pb + 0x10) == 0u ||
        (flags & 0x02u) != 0u) {
        return;
    }
    pb[0x0c] = static_cast<std::uint8_t>(flags | 0x02u);
    const std::uintptr_t pvt = *reinterpret_cast<const std::uintptr_t*>(parent);
    if (opt && pvt == ResolveVma(kVmaVtblLocHkaPose)) {
        HkaPoseSyncModelSpaceFast(pb + 0x38, g_s2_xray.loc_sample_active);
    } else if (opt && pvt == ResolveVma(kVmaVtblLocRagdoll14a0)) {
        GameEngine_LocRagdoll_Vtbl18_UpdateParent(parent, step_arg);
        GameEngine_LocRagdoll_Vtbl20_SyncPose(parent, step_arg);
    } else {
        auto* vtbl = reinterpret_cast<void**>(pvt);
        reinterpret_cast<VtblUpdateFn>(vtbl[0x18 / 8])(parent, step_arg);
        vtbl = *reinterpret_cast<void***>(parent);
        reinterpret_cast<VtblUpdateFn>(vtbl[0x20 / 8])(parent, step_arg);
    }
    pb[0x0c] &= 0xfdu;
    *reinterpret_cast<std::uint32_t*>(pb + 0x10) = 0u;
}

} // namespace

Stage2XRaySnapshot ConsumeStage2XRaySnapshot() noexcept {
    Stage2XRaySnapshot s{};
    s.loc_samples = g_s2_xray.loc_samples.exchange(0, std::memory_order_relaxed);
    s.loc_q1_ns = g_s2_xray.loc_q1_ns.exchange(0, std::memory_order_relaxed);
    s.loc_q1_items = g_s2_xray.loc_q1_items.exchange(0, std::memory_order_relaxed);
    s.loc_q1_hot_vtable = g_s2_xray.loc_q1_hot_vtable.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < Stage2XRaySnapshot::kMaxLocVtbls; ++i) {
        s.loc_q1_vtbls[i].vtable =
            g_s2_xray.loc_q1_vtbls[i].vtable.load(std::memory_order_relaxed);
        s.loc_q1_vtbls[i].items =
            g_s2_xray.loc_q1_vtbls[i].items.exchange(0, std::memory_order_relaxed);
        s.loc_q1_vtbls[i].ns =
            g_s2_xray.loc_q1_vtbls[i].ns.exchange(0, std::memory_order_relaxed);
    }
    s.loc_bones_tot = g_s2_xray.loc_bones_tot.exchange(0, std::memory_order_relaxed);
    s.loc_bones_dirty = g_s2_xray.loc_bones_dirty.exchange(0, std::memory_order_relaxed);
    s.loc_eb0_parent_vtbl = g_s2_xray.loc_eb0_parent_vtbl.exchange(0, std::memory_order_relaxed);
    s.loc_rag_parent_vtbl = g_s2_xray.loc_rag_parent_vtbl.exchange(0, std::memory_order_relaxed);
    s.loc_rag_ext_ns = g_s2_xray.loc_rag_ext_ns.exchange(0, std::memory_order_relaxed);
    s.loc_rag_sync_ns = g_s2_xray.loc_rag_sync_ns.exchange(0, std::memory_order_relaxed);
    s.loc_q2_ns = g_s2_xray.loc_q2_ns.exchange(0, std::memory_order_relaxed);
    s.loc_q2_items = g_s2_xray.loc_q2_items.exchange(0, std::memory_order_relaxed);
    s.loc_q2_hot_vtable = g_s2_xray.loc_q2_hot_vtable.load(std::memory_order_relaxed);

    s.gfx_samples = g_s2_xray.gfx_samples.exchange(0, std::memory_order_relaxed);
    s.gfx_timer_ns = g_s2_xray.gfx_timer_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_gparam_ns = g_s2_xray.gfx_gparam_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_env10_ns = g_s2_xray.gfx_env10_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_l22e0_ns = g_s2_xray.gfx_l22e0_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_l22e0_cnt = g_s2_xray.gfx_l22e0_cnt.exchange(0, std::memory_order_relaxed);
    s.gfx_le92a_ns = g_s2_xray.gfx_le92a_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_le92a_cnt = g_s2_xray.gfx_le92a_cnt.exchange(0, std::memory_order_relaxed);
    s.gfx_s222d_ns = g_s2_xray.gfx_s222d_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_le720_ns = g_s2_xray.gfx_le720_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_le720_cnt = g_s2_xray.gfx_le720_cnt.exchange(0, std::memory_order_relaxed);
    s.gfx_s226a_ns = g_s2_xray.gfx_s226a_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_defq_ns = g_s2_xray.gfx_defq_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_defq_skips = g_s2_xray.gfx_defq_skips.exchange(0, std::memory_order_relaxed);
    s.gfx_sub1018_ns = g_s2_xray.gfx_sub1018_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_sub1062_ns = g_s2_xray.gfx_sub1062_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_sub231c_ns = g_s2_xray.gfx_sub231c_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_list1da2_ns = g_s2_xray.gfx_list1da2_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_list1da2_cnt = g_s2_xray.gfx_list1da2_cnt.exchange(0, std::memory_order_relaxed);
    s.gfx_m2_list_ns = g_s2_xray.gfx_m2_list_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_m2_list_cnt = g_s2_xray.gfx_m2_list_cnt.exchange(0, std::memory_order_relaxed);
    s.gfx_m2_1f6e_ns = g_s2_xray.gfx_m2_1f6e_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_m2_vt40_ns = g_s2_xray.gfx_m2_vt40_ns.exchange(0, std::memory_order_relaxed);
    s.gfx_m2_vt40_vtable = g_s2_xray.gfx_m2_vt40_vtable.load(std::memory_order_relaxed);
    return s;
}

extern "C" {

// ============================================================================
// [12] 0x1d3ebb0 (73 B) — SprjFD4LocationStep::STEP_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocationStep_StepUpdate(void* /*step*/, void* step_arg) noexcept {
    auto** singleton = GuestPtr<void*>(kVmaSingletonLocation);
    void* loc = *singleton;
    if (!loc) {
        ResolveFn<LogErr4Fn>(0x20b55b0ULL)(
            GuestPtr<void>(kVmaStrFD4SingletonH), 0xb1,
            GuestPtr<void>(kVmaStrSingletonMsg), GuestPtr<void>(kVmaStrLocationName));
        loc = *singleton;
    }
    if (NativeOptActive()) {
        GameEngine_Location_Update(loc, step_arg);
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x1d3de40ULL)(loc, step_arg);
    }
}

// ============================================================================
// [13] 0x1d3d610 (291 B) — LocQueue_Pop
// ============================================================================
void* PS4_SYSV_ABI GameEngine_LocQueue_Pop(void* queue) noexcept {
    return LocQueuePopInline(static_cast<std::uint8_t*>(queue));
}

// ============================================================================
// [14] 0x1d3d410 (509 B) — LocQueue_Clear
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocQueue_Clear(void* queue) noexcept {
    auto* q = static_cast<std::uint8_t*>(queue);
    while (true) {
        void* item = LocQueuePopInline(q);
        if (!item) {
            break;
        }
        UnrefRefCountObj(item);
    }
}

// ============================================================================
// [15] 0x1d3de40 (379 B) — SprjFD4Location::Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_Location_Update(void* loc, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(loc);
    const bool opt = NativeOptActive();
    const bool sample = DeepXRayEnabled() && ((g_s2_xray.loc_tick++ & 63ULL) == 0ULL);
    g_s2_xray.loc_sample_active = sample;

    // Queue 1: `[loc + 0x08]` — location object update (`vt+0x18` + `vt+0x20`).
    auto* q1 = *reinterpret_cast<std::uint8_t**>(self + 0x08);
    auto pop_fn = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x1d3d610ULL);
    const std::uint64_t t_q1_0 = sample ? NowNs() : 0ULL;
    std::uint64_t q1_cnt = 0;
    std::uint64_t q1_last_vt = 0;

    const std::uintptr_t kVtblHkaPose = ResolveVma(kVmaVtblLocHkaPose);
    const std::uintptr_t kVtblNode0eb0 = ResolveVma(kVmaVtblLocNode0eb0);
    const std::uintptr_t kVtblSkin1500 = ResolveVma(kVmaVtblLocSkin1500);
    auto record_vtbl = [](std::uint64_t vt, std::uint64_t dt_ns) noexcept {
        for (std::size_t i = 0; i < Stage2XRaySnapshot::kMaxLocVtbls; ++i) {
            auto& b = g_s2_xray.loc_q1_vtbls[i];
            std::uint64_t cur = b.vtable.load(std::memory_order_relaxed);
            if (cur == 0ULL) {
                b.vtable.store(vt, std::memory_order_relaxed);
                cur = vt;
            }
            if (cur == vt) {
                b.items.fetch_add(1, std::memory_order_relaxed);
                b.ns.fetch_add(dt_ns, std::memory_order_relaxed);
                return;
            }
        }
    };

    while (void* obj = opt ? LocQueuePopInline(q1) : pop_fn(q1)) {
        auto* ob = static_cast<std::uint8_t*>(obj);
        const std::uint8_t flags = ob[0x0c];
        if ((flags & 0x01u) != 0u &&
            *reinterpret_cast<const std::uint32_t*>(ob + 0x10) != 0u &&
            (flags & 0x02u) == 0u) {
            ob[0x0c] = static_cast<std::uint8_t>(flags | 0x02u);
            const std::uintptr_t vtbl_addr = *reinterpret_cast<const std::uintptr_t*>(obj);
            const std::uint64_t t_item0 = sample ? NowNs() : 0ULL;
            if (opt && vtbl_addr == kVtblNode0eb0) {
                GameEngine_LocNode_Vtbl18_UpdateParent(obj, step_arg);
                GameEngine_LocNode_Vtbl20_ExtractMat(obj, step_arg);
            } else if (opt && vtbl_addr == kVtblSkin1500) {
                GameEngine_LocSkin_Vtbl18_UpdateParents(obj, step_arg);
                GameEngine_LocSkin_Vtbl20_UploadBonesAndAabb(obj, step_arg);
            } else if (opt && vtbl_addr == kVtblHkaPose) {
                HkaPoseSyncModelSpaceFast(ob + 0x38, sample);
            } else {
                auto* vtbl = reinterpret_cast<void**>(vtbl_addr);
                reinterpret_cast<VtblUpdateFn>(vtbl[0x18 / 8])(obj, step_arg);
                vtbl = *reinterpret_cast<void***>(obj);
                reinterpret_cast<VtblUpdateFn>(vtbl[0x20 / 8])(obj, step_arg);
            }
            if (sample) {
                const std::uint64_t rel_vt = VtableRelVma(obj);
                q1_last_vt = rel_vt;
                record_vtbl(rel_vt, NowNs() - t_item0);
            }
            ob[0x0c] &= 0xfdu;
            *reinterpret_cast<std::uint32_t*>(ob + 0x10) = 0u;
        }
        UnrefRefCountObj(obj);
        ++q1_cnt;
    }
    if (sample) {
        const std::uint64_t dt_q1 = NowNs() - t_q1_0;
        g_s2_xray.loc_q1_ns.fetch_add(dt_q1, std::memory_order_relaxed);
        g_s2_xray.loc_q1_items.fetch_add(q1_cnt, std::memory_order_relaxed);
        if (q1_last_vt) {
            g_s2_xray.loc_q1_hot_vtable.store(q1_last_vt, std::memory_order_relaxed);
        }
    }

    // Queue 2: `[loc + 0x30]` — render-proxy sync (`vt+0x48(obj, RendMan->field_0x20)`).
    auto* rend_man = *GuestPtr<std::uint8_t*>(kVmaSingletonRendMan);
    auto* q2 = *reinterpret_cast<std::uint8_t**>(self + 0x30);
    if (!rend_man) {
        if (opt) {
            GameEngine_LocQueue_Clear(q2);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x1d3d410ULL)(q2);
        }
        if (sample) {
            g_s2_xray.loc_sample_active = false;
            g_s2_xray.loc_samples.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }

    void* rend_ctx = *reinterpret_cast<void**>(rend_man + 0x20);
    const std::uint64_t t_q2_0 = sample ? NowNs() : 0ULL;
    std::uint64_t q2_cnt = 0;
    std::uint64_t q2_last_vt = 0;

    while (void* obj = opt ? LocQueuePopInline(q2) : pop_fn(q2)) {
        auto* vtbl = *reinterpret_cast<void***>(obj);
        if (sample) {
            q2_last_vt = VtableRelVma(obj);
        }
        reinterpret_cast<VtblUpdateFn>(vtbl[0x48 / 8])(obj, rend_ctx);
        UnrefRefCountObj(obj);
        ++q2_cnt;
    }

    if (sample) {
        const std::uint64_t dt_q2 = NowNs() - t_q2_0;
        g_s2_xray.loc_q2_ns.fetch_add(dt_q2, std::memory_order_relaxed);
        g_s2_xray.loc_q2_items.fetch_add(q2_cnt, std::memory_order_relaxed);
        if (q2_last_vt) {
            g_s2_xray.loc_q2_hot_vtable.store(q2_last_vt, std::memory_order_relaxed);
        }
        g_s2_xray.loc_sample_active = false;
        g_s2_xray.loc_samples.fetch_add(1, std::memory_order_relaxed);
    }
}

// ============================================================================
// [16] 0x1d9b340 (98 B) — SprjGraphicsStep::STEP_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_GraphicsStep_StepUpdate(void* step, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(step);
    const bool opt = NativeOptActive();
    const bool sample = DeepXRayEnabled() && ((g_s2_xray.gfx_tick++ & 63ULL) == 0ULL);
    g_s2_xray.gfx_sample_active = sample;

    if (void* gfx_man = *GuestPtr<void*>(kVmaSingletonGfxMan)) {
        if (opt) {
            GameEngine_GraphicsStep_UpdateMain(gfx_man, step_arg);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x1d972e0ULL)(gfx_man, step_arg);
        }
    }
    if (void* man2 = *GuestPtr<void*>(kVmaSingletonGfxMan2)) {
        if (opt) {
            GameEngine_GfxMan2_1f77bd0_Update(man2, step_arg);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x1f77bd0ULL)(man2, step_arg);
        }
    }

    if (sample) {
        g_s2_xray.gfx_samples.fetch_add(1, std::memory_order_relaxed);
    }
    g_s2_xray.gfx_sample_active = false;

    void* sub158 = *reinterpret_cast<void**>(self + 0x158);
    bool advance = true;
    if (sub158 != nullptr) {
        auto* vtbl = *reinterpret_cast<void***>(sub158);
        advance = (reinterpret_cast<VtblBoolFn>(vtbl[0x28 / 8])(sub158) != 0u);
    }
    if (advance) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x1d9df10ULL)(step);
    }
}

// ============================================================================
// [17] 0x1d972e0 (164 B) — GraphicsStep_UpdateMain
// ============================================================================
void PS4_SYSV_ABI GameEngine_GraphicsStep_UpdateMain(void* gfx_man, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(gfx_man);
    auto* arg = static_cast<const std::uint8_t*>(step_arg);
    const bool opt = NativeOptActive();
    const bool sample = g_s2_xray.gfx_sample_active;
    const bool world_frozen = BbCheats::IsWorldFreezeAbLive();

    if (auto* gx_dev = *GuestPtr<std::uint8_t*>(kVmaSingletonGxDev)) {
        const float dt = *reinterpret_cast<const float*>(arg + 0x08);
        const float eff_dt = world_frozen ? 0.0f : dt;
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e464d0ULL)(gx_dev + 0x78c8, eff_dt);
        if (sample) {
            g_s2_xray.gfx_timer_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        }

        if (opt) {
            GameEngine_GXEnvManager_Update(gx_dev + 0x5860, eff_dt);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x221b8c0ULL)(gx_dev + 0x5860, eff_dt);
        }

        auto* s6070 = *reinterpret_cast<std::uint8_t**>(gx_dev + 0x6070);
        if (s6070 != nullptr) {
            void* defq = *reinterpret_cast<void**>(s6070 + 0x440);
            if (defq != nullptr) {
                const std::uint64_t tq = sample ? NowNs() : 0ULL;
                if (opt) {
                    GameEngine_GXDeferredQueue_FlushAll(defq);
                } else {
                    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0e30ec0ULL)(defq);
                }
                if (sample) {
                    g_s2_xray.gfx_defq_ns.fetch_add(NowNs() - tq, std::memory_order_relaxed);
                }
            }
        }
    }

    if (void* sub070 = *GuestPtr<void*>(kVmaSingletonGfx070)) {
        const float dt = *reinterpret_cast<const float*>(arg + 0x08);
        const float eff_dt = world_frozen ? 0.0f : dt;
        const std::uint64_t t1 = sample ? NowNs() : 0ULL;
        if (opt) {
            GameEngine_GfxSub_10180b0(sub070, eff_dt);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x10180b0ULL)(sub070, eff_dt);
        }
        if (sample) {
            g_s2_xray.gfx_sub1018_ns.fetch_add(NowNs() - t1, std::memory_order_relaxed);
        }
    }

    if (void* list58 = *reinterpret_cast<void**>(self + 0x58)) {
        if (opt) {
            GameEngine_GfxList_1da21a0_Update(list58, step_arg);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x1da21a0ULL)(list58, step_arg);
        }
    }
}

// ============================================================================
// [18] 0x221b8c0 (685 B) — GXEnvManager_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXEnvManager_Update(void* env, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(env);
    const bool opt = NativeOptActive();
    const bool sample = g_s2_xray.gfx_sample_active;

    // 1. GParamManager_UpdateAndStepInterpolation (already in dantelion_gx + remo_seam hook!)
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x21842b0ULL)(
            *reinterpret_cast<void**>(self + 0x270), dt);
        if (sample) {
            g_s2_xray.gfx_gparam_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        }
    }

    // 2. Env subsystem `[env + 0x10]` -> 0x223ea40
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x223ea40ULL)(
            *reinterpret_cast<void**>(self + 0x10), dt);
        if (sample) {
            g_s2_xray.gfx_env10_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        }
    }

    // 3. Nested list `[env + 0x20]` -> 0x22e0860
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        std::uint64_t cnt = 1;
        auto* r15 = *reinterpret_cast<std::uint8_t**>(self + 0x20);
        auto fn_22e0860 = ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x22e0860ULL);
        fn_22e0860(r15 + 0x670);
        auto* outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x318);
        for (auto* r12 = *reinterpret_cast<std::uint8_t**>(outer_head);
             r12 != outer_head;
             r12 = *reinterpret_cast<std::uint8_t**>(r12)) {
            auto* inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
            auto* inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
            for (auto* rbx = *reinterpret_cast<std::uint8_t**>(inner_head);
                 rbx != inner_head;) {
                fn_22e0860(*reinterpret_cast<void**>(rbx + 0x18));
                ++cnt;
                rbx = *reinterpret_cast<std::uint8_t**>(rbx);
                if (!opt) {
                    inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
                    inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
                }
            }
            if (!opt) {
                outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x318);
            }
        }
        if (sample) {
            g_s2_xray.gfx_l22e0_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s2_xray.gfx_l22e0_cnt.fetch_add(cnt, std::memory_order_relaxed);
        }
    }

    // 4. Nested list `[env + 0xe8]` -> 0x0e92a40
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        std::uint64_t cnt = 1;
        auto* r15 = *reinterpret_cast<std::uint8_t**>(self + 0xe8);
        auto fn_e92a40 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, float)>(0x0e92a40ULL);
        void* ctx278 = *reinterpret_cast<void**>(r15 + 0x278);
        fn_e92a40(r15 + 0x1c8, ctx278, dt);
        auto* outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x10);
        for (auto* r12 = *reinterpret_cast<std::uint8_t**>(outer_head);
             r12 != outer_head;
             r12 = *reinterpret_cast<std::uint8_t**>(r12)) {
            auto* inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
            auto* inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
            for (auto* rbx = *reinterpret_cast<std::uint8_t**>(inner_head);
                 rbx != inner_head;) {
                fn_e92a40(*reinterpret_cast<void**>(rbx + 0x18),
                          opt ? ctx278 : *reinterpret_cast<void**>(r15 + 0x278), dt);
                ++cnt;
                rbx = *reinterpret_cast<std::uint8_t**>(rbx);
                if (!opt) {
                    inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
                    inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
                }
            }
            if (!opt) {
                outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x10);
            }
        }
        if (sample) {
            g_s2_xray.gfx_le92a_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s2_xray.gfx_le92a_cnt.fetch_add(cnt, std::memory_order_relaxed);
        }
    }

    // 5. `[env + 0xf0]` (0x222d240), `[env + 0xf8]` (0x22327b0), `[env + 0x108]` (0x0e899e0 = ret)
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        if (opt) {
            GameEngine_GfxEnv_Sub222d240(*reinterpret_cast<void**>(self + 0xf0), dt);
            GameEngine_GfxEnv_Sub22327b0(*reinterpret_cast<void**>(self + 0xf8), dt);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x222d240ULL)(
                *reinterpret_cast<void**>(self + 0xf0), dt);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x22327b0ULL)(
                *reinterpret_cast<void**>(self + 0xf8), dt);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e899e0ULL)(
                *reinterpret_cast<void**>(self + 0x108), dt);
        }
        if (sample) {
            g_s2_xray.gfx_s222d_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        }
    }

    // 6. Nested list `[env + 0x150]` -> 0x0e720c0
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        std::uint64_t cnt = 1;
        auto* r15 = *reinterpret_cast<std::uint8_t**>(self + 0x150);
        auto* gx_dev = *GuestPtr<std::uint8_t*>(kVmaSingletonGxDev);
        void* cam = *reinterpret_cast<void**>(gx_dev + 0x5af8);
        if (!cam) {
            cam = *reinterpret_cast<void**>(gx_dev + 0x5ae0);
            if (!cam) {
                cam = *GuestPtr<void*>(kVmaFallbackCameraDc8);
            }
        }
        auto fn_e720c0 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, float)>(0x0e720c0ULL);
        fn_e720c0(r15 + 0x5a0, cam, dt);
        auto* outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x10);
        for (auto* r13 = *reinterpret_cast<std::uint8_t**>(outer_head);
             r13 != outer_head;
             r13 = *reinterpret_cast<std::uint8_t**>(r13)) {
            auto* inner_owner = *reinterpret_cast<std::uint8_t**>(r13 + 0x18);
            auto* inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
            for (auto* rbx = *reinterpret_cast<std::uint8_t**>(inner_head);
                 rbx != inner_head;) {
                fn_e720c0(*reinterpret_cast<void**>(rbx + 0x18), cam, dt);
                ++cnt;
                rbx = *reinterpret_cast<std::uint8_t**>(rbx);
                if (!opt) {
                    inner_owner = *reinterpret_cast<std::uint8_t**>(r13 + 0x18);
                    inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
                }
            }
            if (!opt) {
                outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x10);
            }
        }
        if (sample) {
            g_s2_xray.gfx_le720_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s2_xray.gfx_le720_cnt.fetch_add(cnt, std::memory_order_relaxed);
        }
    }

    // 7. Three 1-byte `ret` calls + `[env + 0x170]` (0x226a0d0) + `[env + 0x178]` (0x0e9fbd0)
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        if (!opt) {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e7b2a0ULL)(
                *reinterpret_cast<void**>(self + 0x158), dt);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e74ac0ULL)(
                *reinterpret_cast<void**>(self + 0x160), dt);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e7d9c0ULL)(
                *reinterpret_cast<void**>(self + 0x168), dt);
        }
        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x226a0d0ULL)(
            *reinterpret_cast<void**>(self + 0x170), dt);

        auto* r15 = *reinterpret_cast<std::uint8_t**>(self + 0x178);
        auto fn_e9fbd0 = ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e9fbd0ULL);
        if (opt) {
            ClampMaxFloatInline(r15 + 0x158);
        } else {
            fn_e9fbd0(r15 + 0x158, dt);
        }
        auto* outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x10);
        for (auto* r12 = *reinterpret_cast<std::uint8_t**>(outer_head);
             r12 != outer_head;
             r12 = *reinterpret_cast<std::uint8_t**>(r12)) {
            auto* inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
            auto* inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
            for (auto* rbx = *reinterpret_cast<std::uint8_t**>(inner_head);
                 rbx != inner_head;) {
                void* item = *reinterpret_cast<void**>(rbx + 0x18);
                if (opt) {
                    ClampMaxFloatInline(item);
                } else {
                    fn_e9fbd0(item, dt);
                }
                rbx = *reinterpret_cast<std::uint8_t**>(rbx);
                if (!opt) {
                    inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
                    inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
                }
            }
            if (!opt) {
                outer_head = *reinterpret_cast<std::uint8_t**>(r15 + 0x10);
            }
        }
        if (!opt) {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x0e91560ULL)(
                *reinterpret_cast<void**>(self + 0x180), dt);
        }
        if (sample) {
            g_s2_xray.gfx_s226a_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        }
    }

    *reinterpret_cast<std::uint32_t*>(self + 0x378) = 0u;
}

// ============================================================================
// [19] 0x0e30ec0 (103 B) — GXDeferredQueue_FlushAll
// ============================================================================
void PS4_SYSV_ABI GameEngine_GXDeferredQueue_FlushAll(void* arr) noexcept {
    auto* self = static_cast<std::uint8_t*>(arr);
    const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(self);
    if (count == 0u) {
        return;
    }
    const bool opt = NativeOptActive();
    const bool sample = g_s2_xray.gfx_sample_active;
    auto fn_0e30290 = ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, int)>(0x0e30290ULL);
    auto** queues = *reinterpret_cast<std::uint8_t***>(self + 0x08);
    std::uint64_t skips = 0;

    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint8_t* q = queues[i];
        // Mode 2 optimization: `0x0e30290` immediately returns `true` whenever
        // `q->cur (+0x10) == q->cap (+0x14)`. Once warmed up, checking this
        // monotonically-growing counter lock-free eliminates 100% of steady-state
        // mutex acquisitions on every worker queue every frame.
        if (opt) {
            const std::uint32_t cur =
                reinterpret_cast<const std::atomic<std::uint32_t>*>(q + 0x10)
                    ->load(std::memory_order_relaxed);
            const std::uint32_t cap =
                reinterpret_cast<const std::atomic<std::uint32_t>*>(q + 0x14)
                    ->load(std::memory_order_relaxed);
            if (cur == cap) {
                ++skips;
                continue;
            }
        }
        void* mtx = q + 0x20;
        auto* mtx_vtbl = *reinterpret_cast<void***>(mtx);
        reinterpret_cast<VtblLockFn>(mtx_vtbl[0x18 / 8])(mtx, 0xffffffffu);
        fn_0e30290(q, 0x32);
        mtx_vtbl = *reinterpret_cast<void***>(mtx);
        reinterpret_cast<VtblUnlockFn>(mtx_vtbl[0x28 / 8])(mtx);
    }
    if (sample && skips > 0) {
        g_s2_xray.gfx_defq_skips.fetch_add(skips, std::memory_order_relaxed);
    }
}

// ============================================================================
// [20] 0x10180b0 (57 B) — GfxSub_10180b0
// ============================================================================
void PS4_SYSV_ABI GameEngine_GfxSub_10180b0(void* obj, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(obj);
    void* p10 = *reinterpret_cast<void**>(self + 0x10);
    if (!p10) {
        return;
    }
    const bool sample = g_s2_xray.gfx_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x1062990ULL)(
        *reinterpret_cast<void**>(self + 0x18), dt);
    const std::uint64_t t1 = sample ? NowNs() : 0ULL;
    ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x231c900ULL)(p10, dt);
    if (sample) {
        const std::uint64_t t2 = NowNs();
        g_s2_xray.gfx_sub1062_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
        g_s2_xray.gfx_sub231c_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
    }
}

// ============================================================================
// [21] 0x1da21a0 (283 B) — GfxList_1da21a0_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_GfxList_1da21a0_Update(void* list_obj, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(list_obj);
    const bool sample = g_s2_xray.gfx_sample_active;
    const std::uint64_t t0 = sample ? NowNs() : 0ULL;
    std::uint64_t cnt = 0;

    auto* head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    auto* node = *reinterpret_cast<std::uint8_t**>(head);
    while (node != head) {
        void* obj = *reinterpret_cast<void**>(node + 0x10);
        if (!obj) {
            auto* next = *reinterpret_cast<std::uint8_t**>(node);
            if (node != *reinterpret_cast<std::uint8_t**>(self + 0x10)) {
                auto* prev = *reinterpret_cast<std::uint8_t**>(node + 0x08);
                *reinterpret_cast<std::uint8_t**>(prev) = next;
                auto* cur_next = *reinterpret_cast<std::uint8_t**>(node);
                *reinterpret_cast<std::uint8_t**>(cur_next + 0x08) = prev;
                void* alloc = *reinterpret_cast<void**>(self + 0x20);
                auto* avtbl = *reinterpret_cast<void***>(alloc);
                reinterpret_cast<VtblFreeFn>(avtbl[0x70 / 8])(alloc, node);
                *reinterpret_cast<std::uint64_t*>(self + 0x18) -= 1u;
            }
            node = next;
            continue;
        }

        ++cnt;
        auto* vtbl = *reinterpret_cast<void***>(obj);
        reinterpret_cast<VtblUpdateFn>(vtbl[0x50 / 8])(obj, step_arg);
        vtbl = *reinterpret_cast<void***>(obj);
        if (reinterpret_cast<VtblBoolFn>(vtbl[0x20 / 8])(obj) != 0u) {
            void* heap = ResolveFn<FindHeapFn>(0x207b720ULL)(obj);
            vtbl = *reinterpret_cast<void***>(obj);
            reinterpret_cast<VtblDtorFn>(vtbl[0x08 / 8])(obj);
            auto* hvtbl = *reinterpret_cast<void***>(heap);
            reinterpret_cast<VtblFreeFn>(hvtbl[0x70 / 8])(heap, obj);

            auto* next = *reinterpret_cast<std::uint8_t**>(node);
            if (node != *reinterpret_cast<std::uint8_t**>(self + 0x10)) {
                auto* prev = *reinterpret_cast<std::uint8_t**>(node + 0x08);
                *reinterpret_cast<std::uint8_t**>(prev) = next;
                auto* cur_next = *reinterpret_cast<std::uint8_t**>(node);
                *reinterpret_cast<std::uint8_t**>(cur_next + 0x08) = prev;
                void* alloc = *reinterpret_cast<void**>(self + 0x20);
                auto* avtbl = *reinterpret_cast<void***>(alloc);
                reinterpret_cast<VtblFreeFn>(avtbl[0x70 / 8])(alloc, node);
                *reinterpret_cast<std::uint64_t*>(self + 0x18) -= 1u;
            }
            node = next;
        } else {
            node = *reinterpret_cast<std::uint8_t**>(node);
        }
    }

    if (sample) {
        g_s2_xray.gfx_list1da2_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        g_s2_xray.gfx_list1da2_cnt.fetch_add(cnt, std::memory_order_relaxed);
    }
}

// ============================================================================
// [22] 0x1f77bd0 (415 B) — GfxMan2_1f77bd0_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_GfxMan2_1f77bd0_Update(void* man, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(man);
    const bool sample = g_s2_xray.gfx_sample_active;
    const bool world_frozen = BbCheats::IsWorldFreezeAbLive();

    // Freeze `step_arg->dt` (+0x08) for steps 2 (`0x1f73850`) and 3 (`0x1f6e000`) as well so
    // particle emitter timers (`[r13+0x28]` in `0x1f6e25a`) cannot keep spawning new
    // `VS_VFX_StandardParticle` draws (+0.5 draws/s leak) while `WorldFreeze` is active.
    alignas(16) std::uint8_t frozen_step_arg[16];
    void* eff_step_arg = step_arg;
    if (world_frozen && step_arg != nullptr) [[unlikely]] {
        std::memcpy(frozen_step_arg, step_arg, sizeof(frozen_step_arg));
        *reinterpret_cast<float*>(frozen_step_arg + 0x08) = 0.0f;
        eff_step_arg = frozen_step_arg;
    }

    // 1. Splice pending list `[man + 0x28]` into `[man + 0x08]` if non-empty.
    auto* head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    const std::uint64_t pending_cnt = *reinterpret_cast<const std::uint64_t*>(self + 0x38);
    if (pending_cnt != 0u) {
        auto* pend_head = *reinterpret_cast<std::uint8_t**>(self + 0x30);
        auto* pend_first = *reinterpret_cast<std::uint8_t**>(pend_head);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*, void*, std::uint64_t)>(0x1f79d60ULL)(
            self + 0x08, head, self + 0x28, pend_first, pend_head, pending_cnt);
        head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    }

    // 2. Active list update (`0x1f73850`).
    {
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        std::uint64_t cnt = 0;
        auto fn_1f73850 = ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, void*)>(0x1f73850ULL);
        auto* node = *reinterpret_cast<std::uint8_t**>(head);
        while (node != head) {
            void* item = *reinterpret_cast<void**>(node + 0x10);
            bool unlink = false;
            if (!item) {
                unlink = true;
            } else {
                ++cnt;
                const std::uint8_t alive = fn_1f73850(item, eff_step_arg);
                item = *reinterpret_cast<void**>(node + 0x10);
                if (alive == 0u) {
                    if (item) {
                        UnrefRefCountObj(item);
                    }
                    *reinterpret_cast<void**>(node + 0x10) = nullptr;
                    unlink = true;
                } else if (!item) {
                    unlink = true;
                }
            }
            auto* next = *reinterpret_cast<std::uint8_t**>(node);
            if (unlink && node != *reinterpret_cast<std::uint8_t**>(self + 0x10)) {
                auto* prev = *reinterpret_cast<std::uint8_t**>(node + 0x08);
                *reinterpret_cast<std::uint8_t**>(prev) = next;
                auto* cur_next = *reinterpret_cast<std::uint8_t**>(node);
                *reinterpret_cast<std::uint8_t**>(cur_next + 0x08) = prev;
                void* alloc = *reinterpret_cast<void**>(self + 0x20);
                auto* avtbl = *reinterpret_cast<void***>(alloc);
                reinterpret_cast<VtblFreeFn>(avtbl[0x70 / 8])(alloc, node);
                *reinterpret_cast<std::uint64_t*>(self + 0x18) -= 1u;
            }
            node = next;
            head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
        }
        if (sample) {
            g_s2_xray.gfx_m2_list_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s2_xray.gfx_m2_list_cnt.fetch_add(cnt, std::memory_order_relaxed);
        }
    }

    // 3. `[man + 0x80]` -> `0x1f6e000(obj80, step_arg, RendMan->field_0x28)`
    if (void* obj80 = *reinterpret_cast<void**>(self + 0x80)) {
        auto** p_rend = GuestPtr<std::uint8_t*>(kVmaSingletonRendMan);
        auto* rend_man = *p_rend;
        if (!rend_man) {
            ResolveFn<LogErr4Fn>(0x20b55b0ULL)(
                GuestPtr<void>(kVmaStrFD4SingletonH), 0xb1,
                GuestPtr<void>(kVmaStrSingletonMsg), GuestPtr<void>(kVmaStrRendManName));
            rend_man = *p_rend;
        }
        void* rend_28 = *reinterpret_cast<void**>(rend_man + 0x28);
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x1f6e000ULL)(obj80, eff_step_arg, rend_28);
        if (sample) {
            g_s2_xray.gfx_m2_1f6e_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        }
    }

    // 4. `[man + 0x70]` -> `vt+0x40(obj70, [man+0x8c] != 0 ? 0.0f : LIVE(dt))`
    // CRITICAL: `bbport_frame_rate.cpp` redirects `0x1f77d4a` (`0x4929170` = 1/30 s) to `LIVE(dt)`
    // so SFX fire/torches/particles remain frame-rate-invariant above 30 FPS!
    if (auto* obj70 = *reinterpret_cast<std::uint8_t**>(self + 0x70)) {
        obj70[0x20] = self[0x98];
        auto* vtbl = *reinterpret_cast<void***>(obj70);
        auto fn_vt40 = reinterpret_cast<VtblFloatFn>(vtbl[0x40 / 8]);
        float step_dt = BbFrameRate::LiveDt();
        if (*reinterpret_cast<const std::uint32_t*>(self + 0x8c) != 0u || world_frozen) [[unlikely]] {
            step_dt = 0.0f;
        }
        const std::uint64_t t0 = sample ? NowNs() : 0ULL;
        fn_vt40(obj70, step_dt);
        if (sample) {
            g_s2_xray.gfx_m2_vt40_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
            g_s2_xray.gfx_m2_vt40_vtable.store(VtableRelVma(obj70), std::memory_order_relaxed);
        }
        *reinterpret_cast<std::uint32_t*>(self + 0x8c) = 0u;
    }
}

// ============================================================================
// [23] 0x0e9fbd0 (24 B) — GfxEnv_ClampMaxFloat
// ============================================================================
void PS4_SYSV_ABI GameEngine_GfxEnv_ClampMaxFloat(void* obj, float /*dt*/) noexcept {
    ClampMaxFloatInline(obj);
}

// ============================================================================
// [24] 0x1d38a00 (1 B) — LocObj_Vtbl18_Noop
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocObj_Vtbl18_Noop(void* /*obj*/, void* /*step_arg*/) noexcept {}

// ============================================================================
// [25] 0x1d38a10 (9 B) — LocObj_Vtbl20_SyncPose
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocObj_Vtbl20_SyncPose(void* obj, void* /*step_arg*/) noexcept {
    GameEngine_HkaPose_SyncModelSpace(static_cast<std::uint8_t*>(obj) + 0x38);
}

// ============================================================================
// [26] 0x06c4f20 (398 B) — HkaPose_SyncModelSpace
// ============================================================================
void PS4_SYSV_ABI GameEngine_HkaPose_SyncModelSpace(void* pose) noexcept {
    if (NativeOptActive()) {
        HkaPoseSyncModelSpaceFast(pose, false);
        return;
    }
    // Mode 1: exact 1:1 scalar-loop + SSE4.1 `vdpps` equivalent.
    auto* self = static_cast<std::uint8_t*>(pose);
    if (self[0x38] != 0u) {
        return;
    }
    const auto* skel = *reinterpret_cast<const std::uint8_t* const*>(self);
    const int num_bones = *reinterpret_cast<const std::int32_t*>(skel + 0x30);
    if (num_bones <= 0) {
        self[0x38] = 1u;
        return;
    }
    const __m128 v_half = _mm_set1_ps(0.5f);
    for (int i = 0; i < num_bones; ++i) {
        auto* flags = *reinterpret_cast<std::uint32_t**>(self + 0x28);
        if ((flags[i] & 0x2u) == 0u) {
            continue;
        }
        const auto* sk = *reinterpret_cast<const std::uint8_t* const*>(self);
        const auto* parents = *reinterpret_cast<const std::int16_t* const*>(sk + 0x18);
        const auto* local_base = *reinterpret_cast<const std::uint8_t* const*>(self + 0x08);
        auto* model_base = *reinterpret_cast<std::uint8_t**>(self + 0x18);
        const std::size_t dst_off = static_cast<std::size_t>(i) * 48u;
        const int p = static_cast<int>(parents[i]);
        if (p == -1) {
            std::memcpy(model_base + dst_off, local_base + dst_off, 48u);
        } else {
            const std::size_t par_off = static_cast<std::size_t>(p) * 48u;
            const __m128 par_pos = _mm_load_ps(reinterpret_cast<const float*>(model_base + par_off));
            const __m128 q1 = _mm_load_ps(reinterpret_cast<const float*>(model_base + par_off + 16u));
            const __m128 par_scl = _mm_load_ps(reinterpret_cast<const float*>(model_base + par_off + 32u));
            const __m128 loc_pos = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off));
            const __m128 q2 = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off + 16u));
            const __m128 loc_scl = _mm_load_ps(reinterpret_cast<const float*>(local_base + dst_off + 32u));

            const __m128 q1_w = _mm_shuffle_ps(q1, q1, 0xff);
            const __m128 w2 = _mm_shuffle_ps(_mm_mul_ps(q1, q1), _mm_mul_ps(q1, q1), 0xff);
            const __m128 t0 = _mm_mul_ps(loc_pos, _mm_sub_ps(w2, v_half));
            const __m128 d0 = _mm_mul_ps(q1, _mm_dp_ps(q1, loc_pos, 0x7f));
            const __m128 q1_c9 = _mm_shuffle_ps(q1, q1, 0xc9);
            const __m128 v_c9 = _mm_shuffle_ps(loc_pos, loc_pos, 0xc9);
            const __m128 c0 = _mm_sub_ps(_mm_mul_ps(q1, v_c9), _mm_mul_ps(q1_c9, loc_pos));
            const __m128 cr0 = _mm_shuffle_ps(c0, c0, 0xc9);
            __m128 pos = _mm_add_ps(_mm_add_ps(t0, d0), _mm_mul_ps(q1_w, cr0));
            pos = _mm_add_ps(_mm_add_ps(pos, pos), par_pos);
            _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off), pos);

            const __m128 q2_w = _mm_shuffle_ps(q2, q2, 0xff);
            const __m128 q2_c9 = _mm_shuffle_ps(q2, q2, 0xc9);
            const __m128 c1 = _mm_sub_ps(_mm_mul_ps(q1, q2_c9), _mm_mul_ps(q1_c9, q2));
            const __m128 cr1 = _mm_shuffle_ps(c1, c1, 0xc9);
            const __m128 xyz = _mm_add_ps(_mm_mul_ps(q2_w, q1),
                                          _mm_add_ps(_mm_mul_ps(q1_w, q2), cr1));
            const __m128 w_lane = _mm_sub_ps(
                _mm_shuffle_ps(_mm_mul_ps(q1, q2), _mm_mul_ps(q1, q2), 0xff),
                _mm_dp_ps(q1, q2, 0x7f));
            _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off + 16u),
                         _mm_blend_ps(xyz, w_lane, 0x8));
            _mm_store_ps(reinterpret_cast<float*>(model_base + dst_off + 32u),
                         _mm_mul_ps(par_scl, loc_scl));
        }
        (*reinterpret_cast<std::uint32_t**>(self + 0x28))[i] &= ~0x2u;
    }
    self[0x38] = 1u;
}

// ============================================================================
// [27] 0x222d240 (181 B) — GfxEnv_Sub222d240
// ============================================================================
void PS4_SYSV_ABI GameEngine_GfxEnv_Sub222d240(void* obj, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(obj);
    const bool opt = NativeOptActive();
    auto fn_e98510 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, float)>(0x0e98510ULL);
    auto resolve_cam = []() -> void* {
        auto* gx_dev = *GuestPtr<std::uint8_t*>(kVmaSingletonGxDev);
        void* cam = *reinterpret_cast<void**>(gx_dev + 0x5af8);
        return cam ? cam : *reinterpret_cast<void**>(gx_dev + 0x5ae8);
    };
    void* cam = resolve_cam();
    fn_e98510(self + 0x340, cam, dt);

    auto* outer_head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    for (auto* r12 = *reinterpret_cast<std::uint8_t**>(outer_head);
         r12 != outer_head;
         r12 = *reinterpret_cast<std::uint8_t**>(r12)) {
        auto* inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
        auto* inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
        for (auto* rbx = *reinterpret_cast<std::uint8_t**>(inner_head);
             rbx != inner_head;) {
            fn_e98510(*reinterpret_cast<void**>(rbx + 0x18), opt ? cam : resolve_cam(), dt);
            rbx = *reinterpret_cast<std::uint8_t**>(rbx);
            if (!opt) {
                inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
                inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
            }
        }
        if (!opt) {
            outer_head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
        }
    }
}

// ============================================================================
// [28] 0x22327b0 (181 B) — GfxEnv_Sub22327b0
// ============================================================================
void PS4_SYSV_ABI GameEngine_GfxEnv_Sub22327b0(void* obj, float dt) noexcept {
    auto* self = static_cast<std::uint8_t*>(obj);
    const bool opt = NativeOptActive();
    auto fn_e9ca90 = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, float)>(0x0e9ca90ULL);
    auto resolve_cam = []() -> void* {
        auto* gx_dev = *GuestPtr<std::uint8_t*>(kVmaSingletonGxDev);
        void* cam = *reinterpret_cast<void**>(gx_dev + 0x5af8);
        return cam ? cam : *reinterpret_cast<void**>(gx_dev + 0x5af0);
    };
    void* cam = resolve_cam();
    fn_e9ca90(self + 0x310, cam, dt);

    auto* outer_head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    for (auto* r12 = *reinterpret_cast<std::uint8_t**>(outer_head);
         r12 != outer_head;
         r12 = *reinterpret_cast<std::uint8_t**>(r12)) {
        auto* inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
        auto* inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
        for (auto* rbx = *reinterpret_cast<std::uint8_t**>(inner_head);
             rbx != inner_head;) {
            fn_e9ca90(*reinterpret_cast<void**>(rbx + 0x18), opt ? cam : resolve_cam(), dt);
            rbx = *reinterpret_cast<std::uint8_t**>(rbx);
            if (!opt) {
                inner_owner = *reinterpret_cast<std::uint8_t**>(r12 + 0x18);
                inner_head = *reinterpret_cast<std::uint8_t**>(inner_owner + 0x08);
            }
        }
        if (!opt) {
            outer_head = *reinterpret_cast<std::uint8_t**>(self + 0x10);
        }
    }
}

// ============================================================================
// [36] 0x06c4f00 (25 B) — HkaPose_SyncAndGetModelPose
// ============================================================================
void* PS4_SYSV_ABI GameEngine_HkaPose_SyncAndGetModelPose(void* pose) noexcept {
    if (NativeOptActive()) {
        HkaPoseSyncModelSpaceFast(pose, false);
    } else {
        GameEngine_HkaPose_SyncModelSpace(pose);
    }
    return static_cast<std::uint8_t*>(pose) + 0x18;
}

// ============================================================================
// [37] 0x1d38ca0 (327 B) — LocHkaPose_ExtractMat3x4
// ============================================================================
std::uint32_t PS4_SYSV_ABI GameEngine_LocHkaPose_ExtractMat3x4(void* loc_pose, void* out_buf,
                                               std::uint32_t count,
                                               std::uint32_t start) noexcept {
    if (NativeOptActive()) {
        return LocHkaPoseExtractMat3x4Fast(loc_pose, out_buf, count, start);
    }
    // Mode 1: exact 1:1 path via `0x06c4f00` + `0x043d4d0`.
    auto* arr = static_cast<std::uint8_t*>(
        ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x06c4f00ULL)(static_cast<std::uint8_t*>(loc_pose) + 0x38));
    const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(arr + 0x08);
    if (size <= start || count == 0u) {
        return 0u;
    }
    const std::uint32_t n = (size - start < count) ? (size - start) : count;
    const auto* qs_base = *reinterpret_cast<const std::uint8_t* const*>(arr);
    auto fn_get4x4 = ResolveFn<void (PS4_SYSV_ABI*)(const void*, void*)>(0x043d4d0ULL);
    auto* dst = static_cast<float*>(out_buf);
    alignas(16) float m4[16];
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t idx = start + k;
        fn_get4x4(qs_base + static_cast<std::size_t>(idx) * 48u, m4);
        float* out = dst + static_cast<std::size_t>(k) * 12u;
        out[0]  = m4[0];  out[1]  = m4[4];  out[2]  = m4[8];  out[3]  = m4[12];
        out[4]  = m4[1];  out[5]  = m4[5];  out[6]  = m4[9];  out[7]  = m4[13];
        out[8]  = m4[2];  out[9]  = m4[6];  out[10] = m4[10]; out[11] = m4[14];
    }
    return n;
}

// ============================================================================
// [38] 0x1d2d110 (92 B) — LocNode_Vtbl18_UpdateParent (0x53a0eb0 +0x18)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocNode_Vtbl18_UpdateParent(void* node, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(node);
    UpdateLocParentInline(*reinterpret_cast<void**>(self + 0x40), step_arg, NativeOptActive());
}

// ============================================================================
// [39] 0x1d2d620 (39 B) — LocNode_Vtbl20_ExtractMat (0x53a0eb0 +0x20)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocNode_Vtbl20_ExtractMat(void* node, void* /*step_arg*/) noexcept {
    auto* self = static_cast<std::uint8_t*>(node);
    auto** slot = *reinterpret_cast<void***>(self + 0x40);
    if (!slot || !*slot) {
        return;
    }
    void* parent = *slot;
    void* out_buf = *reinterpret_cast<void**>(self + 0x60);
    const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(self + 0x58);
    const std::uintptr_t parent_vtbl = *reinterpret_cast<const std::uintptr_t*>(parent);
    if (g_s2_xray.loc_eb0_parent_vtbl.load(std::memory_order_relaxed) == 0ULL &&
        g_ge_image_base != 0 && parent_vtbl >= g_ge_image_base) {
        g_s2_xray.loc_eb0_parent_vtbl.store(parent_vtbl - g_ge_image_base,
                                            std::memory_order_relaxed);
    }
    if (NativeOptActive()) {
        if (parent_vtbl == ResolveVma(kVmaVtblLocRagdoll14a0)) {
            GameEngine_LocRagdoll_Vtbl40_CopyMats(parent, out_buf, count, 0u);
            return;
        }
        if (parent_vtbl == ResolveVma(kVmaVtblLocWorldMul1770)) {
            GameEngine_LocWorldMul_Vtbl40_ExtractMat(parent, out_buf, count, 0u);
            return;
        }
        if (parent_vtbl == ResolveVma(kVmaVtblLocHkaPose)) {
            LocHkaPoseExtractMat3x4Fast(parent, out_buf, count, 0u);
            return;
        }
    }
    auto* vtbl = *reinterpret_cast<void***>(parent);
    using ExtractFn = std::uint32_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
    reinterpret_cast<ExtractFn>(vtbl[0x40 / 8])(parent, out_buf, count, 0u);
}

// ============================================================================
// [40] 0x1d37340 (186 B) — LocSkin_Vtbl18_UpdateParents (0x53a1500 +0x18)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocSkin_Vtbl18_UpdateParents(void* skin, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(skin);
    const bool opt = NativeOptActive();
    UpdateLocParentInline(*reinterpret_cast<void**>(self + 0x40), step_arg, opt);
    UpdateLocParentInline(*reinterpret_cast<void**>(self + 0x60), step_arg, opt);
}

// ============================================================================
// [41] 0x1d37400 (1,125 B) — LocSkin_Vtbl20_UploadBonesAndAabb (0x53a1500 +0x20)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocSkin_Vtbl20_UploadBonesAndAabb(void* skin, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(skin);
    const bool opt = NativeOptActive();

    const __m128 kInitMin = _mm_setr_ps(3.4028234663852886e+38f, 3.4028234663852886e+38f,
                                        3.4028234663852886e+38f, 1.0f);
    const __m128 kInitMax = _mm_setr_ps(-3.4028234663852886e+38f, -3.4028234663852886e+38f,
                                        -3.4028234663852886e+38f, 1.0f);
    _mm_store_ps(reinterpret_cast<float*>(self + 0x80), kInitMin);
    _mm_store_ps(reinterpret_cast<float*>(self + 0x90), kInitMax);

    const auto* bone_info = *reinterpret_cast<const std::uint8_t* const*>(self + 0x160);
    const std::uint32_t num_bones = *reinterpret_cast<const std::uint16_t*>(bone_info);
    if (num_bones == 0u) {
        if (void* p158 = *reinterpret_cast<void**>(self + 0x158)) {
            auto* vtbl = *reinterpret_cast<void***>(p158);
            reinterpret_cast<VtblUpdateFn>(vtbl[0x50 / 8])(p158, step_arg);
        }
        return;
    }

    struct TempVec {
        std::uint64_t pad0;
        void* data;
        std::uint64_t size;
        std::uint64_t cap;
        void* alloc;
    };
    auto alloc_tls_vec = [](TempVec& v, std::uint32_t n) noexcept -> void* {
        auto** tls_slot = GuestTlsSlot<std::uint8_t*>(kVmaTlsScratchHeapGot);
        std::uint8_t* heap_holder = *tls_slot;
        if (!heap_holder) {
            ResolveFn<void (PS4_SYSV_ABI*)()>(0x207d250ULL)();
            heap_holder = *GuestTlsSlot<std::uint8_t*>(kVmaTlsScratchHeapGot);
        }
        void* alloc = heap_holder + 0x28;
        auto* avtbl = *reinterpret_cast<void***>(alloc);
        std::uint64_t caps = 0;
        using GetCapsFn = void (PS4_SYSV_ABI*)(void*, void*, int);
        reinterpret_cast<GetCapsFn>(avtbl[0x20 / 8])(&caps, alloc, 0);
        if ((caps & 0x20u) == 0u) {
            ResolveFn<LogErr3Fn>(0x20b55b0ULL)(nullptr, 0x3e,
                                               GuestPtr<void>(kVmaStrIncompatHeap));
        }
        v.data = nullptr;
        v.size = 0;
        v.cap = 0;
        v.alloc = alloc;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, std::uint64_t)>(0x1ca0d10ULL)(&v, static_cast<std::uint64_t>(n));
        return v.data;
    };
    auto free_tls_vec = [](TempVec& v) noexcept {
        if (v.data) {
            auto* avtbl = *reinterpret_cast<void***>(v.alloc);
            reinterpret_cast<VtblFreeFn>(avtbl[0x70 / 8])(v.alloc, v.data);
            v.data = nullptr;
            v.size = 0;
            v.cap = 0;
        }
    };

    auto extract_from_slot = [opt](void* slot_addr, void* dst, std::uint32_t n) noexcept {
        if (!slot_addr) {
            return;
        }
        void* parent = *reinterpret_cast<void**>(slot_addr);
        if (!parent) {
            return;
        }
        if (opt) {
            const std::uintptr_t pvt = *reinterpret_cast<const std::uintptr_t*>(parent);
            if (pvt == ResolveVma(kVmaVtblLocRagdoll14a0)) {
                GameEngine_LocRagdoll_Vtbl40_CopyMats(parent, dst, n, 0u);
                return;
            }
            if (pvt == ResolveVma(kVmaVtblLocWorldMul1770)) {
                GameEngine_LocWorldMul_Vtbl40_ExtractMat(parent, dst, n, 0u);
                return;
            }
            if (pvt == ResolveVma(kVmaVtblLocHkaPose)) {
                LocHkaPoseExtractMat3x4Fast(parent, dst, n, 0u);
                return;
            }
        }
        auto* vtbl = *reinterpret_cast<void***>(parent);
        using ExtractFn = std::uint32_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
        reinterpret_cast<ExtractFn>(vtbl[0x40 / 8])(parent, dst, n, 0u);
    };

    // Mode 2 zero-allocation stack scratch for up to 256 bones (12 KiB each; eliminates
    // 106 heap allocations + 106 heap frees per frame across 53 active characters!).
    constexpr std::uint32_t kStackMaxBones = 256u;
    alignas(32) float stack_mat0[kStackMaxBones * 12u];
    alignas(32) float stack_mat1[kStackMaxBones * 12u];
    const bool use_stack = opt && (num_bones <= kStackMaxBones);

    TempVec vec0{};
    void* mat0 = use_stack ? static_cast<void*>(stack_mat0) : alloc_tls_vec(vec0, num_bones);
    extract_from_slot(*reinterpret_cast<void**>(self + 0x40), mat0, num_bones);

    bool need_prev = false;
    if (self[0x78] != 0u) {
        const auto* p158 = *reinterpret_cast<const std::uint8_t* const*>(self + 0x158);
        const auto* p490 = p158 ? *reinterpret_cast<const std::uint8_t* const*>(p158 + 0x490)
                                : nullptr;
        need_prev = !(p490 && p490[0x4b] != 0u);
    }

    void* skin_target = self + 0xa0;
    void* skin_updater = *GuestPtr<void*>(kVmaSkinUpdaterGlobal);
    using QueueBonesFn = std::uint8_t (PS4_SYSV_ABI*)(void*, void*, void*, void*);
    using UploadBonesFn = void (PS4_SYSV_ABI*)(void*, void*, void*, void*);

    if (!need_prev) {
        bool queued = false;
        if (skin_updater) {
            queued = (ResolveFn<QueueBonesFn>(0x21cba80ULL)(
                          skin_updater, skin_target, mat0, nullptr) != 0u);
        }
        if (!queued) {
            ResolveFn<UploadBonesFn>(0x21c8c50ULL)(skin_target, mat0, nullptr, nullptr);
        }
    } else {
        TempVec vec1{};
        void* mat1 = use_stack ? static_cast<void*>(stack_mat1) : alloc_tls_vec(vec1, num_bones);
        extract_from_slot(*reinterpret_cast<void**>(self + 0x60), mat1, num_bones);
        bool queued = false;
        if (skin_updater) {
            queued = (ResolveFn<QueueBonesFn>(0x21cba80ULL)(
                          skin_updater, skin_target, mat0, mat1) != 0u);
        }
        if (!queued) {
            ResolveFn<UploadBonesFn>(0x21c8c50ULL)(skin_target, mat0, mat1, nullptr);
        }
        if (!use_stack) {
            free_tls_vec(vec1);
        }
    }

    // Bone AABB union loop (`01d37680..01d377ff`): register-cached acc_min / acc_max.
    const auto* aabb_base = *reinterpret_cast<const std::uint8_t* const*>(
        *reinterpret_cast<const std::uint8_t* const*>(self + 0x160) + 0x08);
    const auto* m_bytes = static_cast<const std::uint8_t*>(mat0);
    const __m128 v_zero = _mm_setzero_ps();
    const __m128 v_0001 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    __m128 acc_min = kInitMin;
    __m128 acc_max = kInitMax;

    for (std::uint32_t k = 0; k < num_bones; ++k) {
        const auto* ab = aabb_base + static_cast<std::size_t>(k) * 64u;
        const __m128 bmin = _mm_load_ps(reinterpret_cast<const float*>(ab + 0x00));
        const __m128 bmax = _mm_load_ps(reinterpret_cast<const float*>(ab + 0x10));
        if (_mm_movemask_ps(_mm_cmplt_ps(bmax, bmin)) != 0) {
            continue;
        }
        const auto* mk = reinterpret_cast<const float*>(m_bytes + static_cast<std::size_t>(k) * 48u);
        const __m128 r0 = _mm_loadu_ps(mk + 0);
        const __m128 r1 = _mm_loadu_ps(mk + 4);
        const __m128 r2 = _mm_loadu_ps(mk + 8);

        // Transpose 3x4 rows -> 4 columns `(col0, col1, col2, col3)` with col3.w = 1.
        const __m128 lo01 = _mm_movelh_ps(r0, r1);
        const __m128 hi01 = _mm_movehl_ps(r1, r0);
        const __m128 r2_lo = _mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(mk + 8)));
        const __m128 r2_hi = _mm_movehl_ps(v_0001, r2);
        const __m128 col0 = _mm_shuffle_ps(lo01, r2_lo, 0x88);
        const __m128 col1 = _mm_shuffle_ps(lo01, r2_lo, 0xdd);
        const __m128 col2 = _mm_shuffle_ps(hi01, r2_hi, 0x88);
        const __m128 col3 = _mm_shuffle_ps(hi01, r2_hi, 0xdd);

        const __m128 ext = _mm_sub_ps(bmax, bmin);
        const __m128 ex = _mm_mul_ps(_mm_shuffle_ps(ext, ext, 0x00), col0);
        const __m128 ey = _mm_mul_ps(_mm_shuffle_ps(ext, ext, 0x55), col1);
        const __m128 ez = _mm_mul_ps(_mm_shuffle_ps(ext, ext, 0xaa), col2);

        const __m128 base = _mm_fmadd_ps(
            _mm_shuffle_ps(bmin, bmin, 0x00), col0,
            _mm_fmadd_ps(_mm_shuffle_ps(bmin, bmin, 0x55), col1,
                         _mm_fmadd_ps(_mm_shuffle_ps(bmin, bmin, 0xaa), col2, col3)));

        const __m128 neg_sum =
            _mm_add_ps(_mm_min_ps(ex, v_zero),
                       _mm_add_ps(_mm_min_ps(ey, v_zero), _mm_min_ps(ez, v_zero)));
        const __m128 pos_sum =
            _mm_add_ps(_mm_max_ps(ex, v_zero),
                       _mm_add_ps(_mm_max_ps(ey, v_zero), _mm_max_ps(ez, v_zero)));

        acc_min = _mm_min_ps(acc_min, _mm_add_ps(base, neg_sum));
        acc_max = _mm_max_ps(acc_max, _mm_add_ps(base, pos_sum));
    }

    _mm_store_ps(reinterpret_cast<float*>(self + 0x80), _mm_blend_ps(acc_min, v_0001, 0x8));
    _mm_store_ps(reinterpret_cast<float*>(self + 0x90), _mm_blend_ps(acc_max, v_0001, 0x8));

    if (!use_stack) {
        free_tls_vec(vec0);
    }

    if (void* p158 = *reinterpret_cast<void**>(self + 0x158)) {
        auto* vtbl = *reinterpret_cast<void***>(p158);
        reinterpret_cast<VtblUpdateFn>(vtbl[0x50 / 8])(p158, step_arg);
    }
}

// ============================================================================
// [55] 0x1d36a90 (92 B) — LocRagdoll_Vtbl18_UpdateParent (0x53a14a0 +0x18)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocRagdoll_Vtbl18_UpdateParent(void* ragdoll, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(ragdoll);
    UpdateLocParentInline(*reinterpret_cast<void**>(self + 0x40), step_arg, NativeOptActive());
}

// ============================================================================
// [56] 0x1d36af0 (453 B) — LocRagdoll_Vtbl20_SyncPose (0x53a14a0 +0x20)
// ============================================================================
void PS4_SYSV_ABI GameEngine_LocRagdoll_Vtbl20_SyncPose(void* ragdoll, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(ragdoll);
    const bool opt = NativeOptActive();
    const bool sample = g_s2_xray.loc_sample_active;

    auto extract_parent = [self, opt, sample]() noexcept {
        auto** slot = *reinterpret_cast<void***>(self + 0x40);
        if (!slot || !*slot) {
            return;
        }
        void* parent = *slot;
        const auto* info = *reinterpret_cast<const std::uint8_t* const*>(self + 0x60);
        const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(info + 0x04);
        void* dst = *reinterpret_cast<void**>(self + 0x78);
        const std::uintptr_t pvt = *reinterpret_cast<const std::uintptr_t*>(parent);
        if (sample && g_s2_xray.loc_rag_parent_vtbl.load(std::memory_order_relaxed) == 0ULL &&
            g_ge_image_base != 0 && pvt >= g_ge_image_base) {
            g_s2_xray.loc_rag_parent_vtbl.store(pvt - g_ge_image_base, std::memory_order_relaxed);
        }
        const std::uint64_t te0 = sample ? NowNs() : 0ULL;
        if (opt && pvt == ResolveVma(kVmaVtblLocWorldMul1770)) {
            GameEngine_LocWorldMul_Vtbl40_ExtractMat(parent, dst, count, 0u);
        } else if (opt && pvt == ResolveVma(kVmaVtblLocHkaPose)) {
            LocHkaPoseExtractMat3x4Fast(parent, dst, count, 0u);
        } else {
            auto* vtbl = reinterpret_cast<void**>(pvt);
            using ExtractFn = std::uint32_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
            reinterpret_cast<ExtractFn>(vtbl[0x40 / 8])(parent, dst, count, 0u);
        }
        if (sample) {
            g_s2_xray.loc_rag_ext_ns.fetch_add(NowNs() - te0, std::memory_order_relaxed);
        }
    };

    using Sub17ff1a0Fn = void (PS4_SYSV_ABI*)(int, void*, void*, void*, void*);
    using Sub1804bd0Fn = void (PS4_SYSV_ABI*)(void*, void*, void*);
    using Sub1803490Fn = void (PS4_SYSV_ABI*)(void*, void*, void*);
    using Sub1804dd0Fn = void (PS4_SYSV_ABI*)(void*, void*, void*, void*);

    const std::int32_t req_mode = *reinterpret_cast<const std::int32_t*>(self + 0x6c);
    std::int32_t cur_mode = 0;

    switch (static_cast<std::uint32_t>(req_mode + 1)) {
        case 0u: // req_mode == -1
            cur_mode = *reinterpret_cast<const std::int32_t*>(self + 0x68);
            break;
        case 1u: { // req_mode == 0
            const std::int32_t prev_mode = *reinterpret_cast<const std::int32_t*>(self + 0x68);
            if (static_cast<std::uint32_t>(prev_mode - 1) < 2u) {
                extract_parent();
                ResolveFn<Sub1804bd0Fn>(0x1804bd0ULL)(*reinterpret_cast<void**>(self + 0x58),
                                                      *reinterpret_cast<void**>(self + 0x78),
                                                      *reinterpret_cast<void**>(self + 0x60));
            }
            auto* r8 = *reinterpret_cast<std::uint8_t**>(self + 0x58);
            auto* rsi = *reinterpret_cast<std::uint8_t**>(r8 + 0x28);
            void* rcx = *reinterpret_cast<void**>(rsi + 0x10);
            ResolveFn<Sub17ff1a0Fn>(0x17ff1a0ULL)(0, rsi + 0x20, nullptr, rcx, r8 + 0x30);
            cur_mode = *reinterpret_cast<const std::int32_t*>(self + 0x6c);
            *reinterpret_cast<std::int32_t*>(self + 0x68) = cur_mode;
            break;
        }
        case 2u: // req_mode == 1
        case 3u: { // req_mode == 2
            auto* r8 = *reinterpret_cast<std::uint8_t**>(self + 0x58);
            auto* rsi = *reinterpret_cast<std::uint8_t**>(r8 + 0x28);
            void* rcx = *reinterpret_cast<void**>(rsi + 0x10);
            ResolveFn<Sub17ff1a0Fn>(0x17ff1a0ULL)(2, rsi + 0x20, nullptr, rcx, r8 + 0x30);
            cur_mode = *reinterpret_cast<const std::int32_t*>(self + 0x6c);
            *reinterpret_cast<std::int32_t*>(self + 0x68) = cur_mode;
            break;
        }
        default:
            cur_mode = req_mode;
            *reinterpret_cast<std::int32_t*>(self + 0x68) = cur_mode;
            break;
    }

    switch (static_cast<std::uint32_t>(cur_mode + 1)) {
        case 0u: // -1
        case 2u: //  1
            extract_parent();
            break;
        case 1u: //  0
            extract_parent();
            if ((self[0x70] & 0x01u) != 0u) {
                const std::uint64_t ts0 = sample ? NowNs() : 0ULL;
                ResolveFn<Sub1804bd0Fn>(0x1804bd0ULL)(*reinterpret_cast<void**>(self + 0x58),
                                                      *reinterpret_cast<void**>(self + 0x78),
                                                      *reinterpret_cast<void**>(self + 0x60));
                if (sample) {
                    g_s2_xray.loc_rag_sync_ns.fetch_add(NowNs() - ts0, std::memory_order_relaxed);
                }
            }
            break;
        case 3u: //  2
            extract_parent();
            {
                const std::uint64_t ts0 = sample ? NowNs() : 0ULL;
                ResolveFn<Sub1804dd0Fn>(0x1804dd0ULL)(*reinterpret_cast<void**>(self + 0x58),
                                                      step_arg,
                                                      *reinterpret_cast<void**>(self + 0x78),
                                                      *reinterpret_cast<void**>(self + 0x60));
                if (sample) {
                    g_s2_xray.loc_rag_sync_ns.fetch_add(NowNs() - ts0, std::memory_order_relaxed);
                }
            }
            break;
        case 4u: //  3
        case 5u: //  4
            extract_parent();
            {
                const std::uint64_t ts0 = sample ? NowNs() : 0ULL;
                ResolveFn<Sub1803490Fn>(0x1803490ULL)(*reinterpret_cast<void**>(self + 0x58),
                                                      *reinterpret_cast<void**>(self + 0x78),
                                                      *reinterpret_cast<void**>(self + 0x60));
                if (sample) {
                    g_s2_xray.loc_rag_sync_ns.fetch_add(NowNs() - ts0, std::memory_order_relaxed);
                }
            }
            break;
        default:
            break;
    }

    self[0x70] &= 0xfeu;
}

// ============================================================================
// [57] 0x1d36e50 (68 B) — LocRagdoll_Vtbl40_CopyMats (0x53a14a0 +0x40)
// ============================================================================
std::uint32_t PS4_SYSV_ABI GameEngine_LocRagdoll_Vtbl40_CopyMats(void* ragdoll, void* dst, std::uint32_t count,
                                                 std::uint32_t start) noexcept {
    const auto* self = static_cast<const std::uint8_t*>(ragdoll);
    const auto* info = *reinterpret_cast<const std::uint8_t* const*>(self + 0x60);
    const std::uint32_t total = *reinterpret_cast<const std::uint32_t*>(info + 0x04);
    if (total <= start) {
        return 0u;
    }
    const std::uint32_t rem = total - start;
    const std::uint32_t n = (rem > count) ? count : rem;
    const auto* src = *reinterpret_cast<const std::uint8_t* const*>(self + 0x78) +
                      static_cast<std::size_t>(start) * 48u;
    const std::size_t bytes = static_cast<std::size_t>(n) * 48u;
    if (NativeOptActive()) {
        std::memcpy(dst, src, bytes);
    } else {
        ResolveFn<void* (PS4_SYSV_ABI*)(void*, const void*, std::size_t)>(0x261a1b0ULL)(dst, src, bytes);
    }
    return n;
}

// ============================================================================
// [72] 0x1d3ae20 (485 B) — LocWorldMul_Vtbl40_ExtractMat (0x53a1770 +0x40)
//
// Transforms extracted bone 3x4 matrices by the character root 4x4 matrix.
// Mode 2 fuses `LocHkaPoseExtractMat3x4Fast` + FMA3 world multiply in a single
// pass (0 stack spills, 0 intermediate memory write/read per bone!).
// ============================================================================
std::uint32_t PS4_SYSV_ABI GameEngine_LocWorldMul_Vtbl40_ExtractMat(void* loc_mul, void* out_buf,
                                                    std::uint32_t count,
                                                    std::uint32_t start) noexcept {
    auto* self = static_cast<std::uint8_t*>(loc_mul);
    auto** slot40 = *reinterpret_cast<void***>(self + 0x40);
    if (!slot40 || !*slot40) {
        return 0u;
    }
    void* p40 = *slot40;
    alignas(16) float wm[16];
    {
        auto* v40 = *reinterpret_cast<void***>(p40);
        using GetMatFn = std::uint32_t (PS4_SYSV_ABI*)(void*, float*, std::uint32_t);
        if (reinterpret_cast<GetMatFn>(v40[0x28 / 8])(p40, wm, 0u) == 0u) {
            return 0u;
        }
    }

    auto** slot60 = *reinterpret_cast<void***>(self + 0x60);
    if (!slot60 || !*slot60) {
        return 0u;
    }
    void* p60 = *slot60;
    const bool opt = NativeOptActive();

    const __m128 w0 = _mm_load_ps(wm + 0);
    const __m128 w1 = _mm_load_ps(wm + 4);
    const __m128 w2 = _mm_load_ps(wm + 8);

    const __m128 w0x = _mm_shuffle_ps(w0, w0, 0x00);
    const __m128 w1x = _mm_shuffle_ps(w1, w1, 0x00);
    const __m128 w2x = _mm_shuffle_ps(w2, w2, 0x00);
    const __m128 tx  = _mm_setr_ps(0.0f, 0.0f, 0.0f, wm[12]);

    const __m128 w0y = _mm_shuffle_ps(w0, w0, 0x55);
    const __m128 w1y = _mm_shuffle_ps(w1, w1, 0x55);
    const __m128 w2y = _mm_shuffle_ps(w2, w2, 0x55);
    const __m128 ty  = _mm_setr_ps(0.0f, 0.0f, 0.0f, wm[13]);

    const __m128 w0z = _mm_shuffle_ps(w0, w0, 0xaa);
    const __m128 w1z = _mm_shuffle_ps(w1, w1, 0xaa);
    const __m128 w2z = _mm_shuffle_ps(w2, w2, 0xaa);
    const __m128 tz  = _mm_setr_ps(0.0f, 0.0f, 0.0f, wm[14]);

    // Mode 2 fused single-pass path when `[loc+0x60]` is `0x53a15c0` (`LocHkaPose`):
    // converts `hkQsTransform` -> 3x4 in XMM registers and immediately FMA-multiplies
    // by `wm`, cutting per-bone L1 memory traffic in half across ~98 calls/frame!
    if (opt && *reinterpret_cast<const std::uintptr_t*>(p60) == ResolveVma(kVmaVtblLocHkaPose)) {
        auto* pose = static_cast<std::uint8_t*>(p60) + 0x38;
        HkaPoseSyncModelSpaceFast(pose, g_s2_xray.loc_sample_active);
        const auto* arr = pose + 0x18;
        const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(arr + 0x08);
        if (size <= start || count == 0u) {
            return 0u;
        }
        const std::uint32_t n = (size - start < count) ? (size - start) : count;
        const auto* qs_base = *reinterpret_cast<const float* const*>(arr) +
                              static_cast<std::size_t>(start) * 12u;
        auto* dst = static_cast<float*>(out_buf);

        for (std::uint32_t k = 0; k < n; ++k) {
            const float* p = qs_base + static_cast<std::size_t>(k) * 12u;
            const float ptx = p[0], pty = p[1], ptz = p[2];
            const float qx = p[4], qy = p[5], qz = p[6], qw = p[7];
            const float sx = p[8], sy = p[9], sz = p[10];

            const float x2 = qx + qx;
            const float y2 = qy + qy;
            const float z2 = qz + qz;
            const float xx = qx * x2;
            const float xy = qx * y2;
            const float xz = qx * z2;
            const float yy = qy * y2;
            const float yz = qy * z2;
            const float zz = qz * z2;
            const float wx = qw * x2;
            const float wy = qw * y2;
            const float wz = qw * z2;

            const __m128 r0 =
                _mm_setr_ps((1.0f - (yy + zz)) * sx, (xy - wz) * sy, (xz + wy) * sz, ptx);
            const __m128 r1 =
                _mm_setr_ps((xy + wz) * sx, (1.0f - (xx + zz)) * sy, (yz - wx) * sz, pty);
            const __m128 r2 =
                _mm_setr_ps((xz - wy) * sx, (yz + wx) * sy, (1.0f - (xx + yy)) * sz, ptz);

            const __m128 o0 = _mm_fmadd_ps(w0x, r0, _mm_fmadd_ps(w1x, r1, _mm_fmadd_ps(w2x, r2, tx)));
            const __m128 o1 = _mm_fmadd_ps(w0y, r0, _mm_fmadd_ps(w1y, r1, _mm_fmadd_ps(w2y, r2, ty)));
            const __m128 o2 = _mm_fmadd_ps(w0z, r0, _mm_fmadd_ps(w1z, r1, _mm_fmadd_ps(w2z, r2, tz)));

            float* out = dst + static_cast<std::size_t>(k) * 12u;
            _mm_storeu_ps(out + 0, o0);
            _mm_storeu_ps(out + 4, o1);
            _mm_storeu_ps(out + 8, o2);
        }
        return n;
    }

    auto* v60 = *reinterpret_cast<void***>(p60);
    using ExtractFn = std::uint32_t (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
    const std::uint32_t n = reinterpret_cast<ExtractFn>(v60[0x40 / 8])(p60, out_buf, count, start);
    if (n == 0u) {
        return 0u;
    }

    auto* dst = static_cast<float*>(out_buf);
    for (std::uint32_t k = 0; k < n; ++k) {
        float* m = dst + static_cast<std::size_t>(k) * 12u;
        const __m128 r0 = _mm_loadu_ps(m + 0);
        const __m128 r1 = _mm_loadu_ps(m + 4);
        const __m128 r2 = _mm_loadu_ps(m + 8);
        const __m128 o0 = _mm_fmadd_ps(w0x, r0, _mm_fmadd_ps(w1x, r1, _mm_fmadd_ps(w2x, r2, tx)));
        const __m128 o1 = _mm_fmadd_ps(w0y, r0, _mm_fmadd_ps(w1y, r1, _mm_fmadd_ps(w2y, r2, ty)));
        const __m128 o2 = _mm_fmadd_ps(w0z, r0, _mm_fmadd_ps(w1z, r1, _mm_fmadd_ps(w2z, r2, tz)));
        _mm_storeu_ps(m + 0, o0);
        _mm_storeu_ps(m + 4, o1);
        _mm_storeu_ps(m + 8, o2);
    }
    return n;
}

} // extern "C"

} // namespace BbGameEngine

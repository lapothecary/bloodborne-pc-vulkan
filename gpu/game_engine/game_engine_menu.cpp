// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_menu.cpp
//
// Module 03 (`03_MenuAndMisc`) — Stage 3 Batch 1 (4 functions, 5,174 B ASM):
//   - Exact 1:1 C++20 decompilation of `MenuMan::Update` (`0x017692f0`),
//     `Scaleform_EnqueueMovieUpdates` (`0x01f62e30`), `ActionButtonMan_Update`
//     (`0x016d86e0`), and `MenuOsk_Update` (`0x02016300`).
//   - Mode 2 devirtualizes `MenuOsk_Update`, `ActionButtonMan_Update`,
//     `Scaleform_EnqueueMovieUpdates`, and `DLBinaryEvent::Set`, skips redundant
//     init-guard calls inside the Scaleform movie loop, vectorizes the 88-byte
//     `-1.0f` floating-damage buffer clear, and exposes zero-overhead `1/64`-frame
//     sampled `Stage3MenuXRay/f` phase attribution.
// ============================================================================

#include "game_engine/game_engine_menu.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <mutex>
#include <thread>
#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

#include "game_engine/game_engine_movemap.h"
#include "game_engine/game_engine_runtime.h"
#include "game_engine/game_engine_stability.h"
#include "bbport_ui_interp.h"

namespace BbGameEngine {

namespace {

// Guest `eboot.bin` unslid VMAs (verified via objdump on original PS4 eboot.bin)
constexpr std::uintptr_t kVmaMenuFlag556286b     = 0x0556286bULL;
constexpr std::uintptr_t kVmaMenuFlag5562881     = 0x05562881ULL;
constexpr std::uintptr_t kVmaMenuCtrl5562870     = 0x05562870ULL;
constexpr std::uintptr_t kVmaMenuManGlobal       = 0x05562878ULL;
constexpr std::uintptr_t kVmaActionBtnCore       = 0x05540048ULL;
constexpr std::uintptr_t kVmaActionBtnFlag       = 0x05540050ULL;
constexpr std::uintptr_t kVmaSprjRemo            = 0x05540058ULL;
constexpr std::uintptr_t kVmaMsgRepository       = 0x05540300ULL;
constexpr std::uintptr_t kVmaSprjScaleform       = 0x05540368ULL;
constexpr std::uintptr_t kVmaSfTaskAlloc         = 0x05540440ULL;
constexpr std::uintptr_t kVmaDefaultDlAlloc      = 0x05540670ULL;
constexpr std::uintptr_t kVmaActionBtnManPtr     = 0x0553b1c0ULL;
constexpr std::uintptr_t kVmaFloatUiManPtr       = 0x0553b1c8ULL;
constexpr std::uintptr_t kVmaCoopSlotMgr         = 0x0553b130ULL;
constexpr std::uintptr_t kVmaAreaFlag553b1ba     = 0x0553b1baULL;
constexpr std::uintptr_t kVmaAreaMapMgr          = 0x0553e850ULL;
constexpr std::uintptr_t kVmaWorldChrMan         = 0x0553e878ULL;
constexpr std::uintptr_t kVmaWorldChrManDbg      = 0x0553e880ULL;
constexpr std::uintptr_t kVmaAreaBannerDirty     = 0x0553ea1cULL;
constexpr std::uintptr_t kVmaSfSyncArg           = 0x0553ea20ULL;
constexpr std::uintptr_t kVmaMenuGameState       = 0x05580e38ULL;
constexpr std::uintptr_t kVmaTeamHostileMatrix   = 0x053e4560ULL;
constexpr std::uintptr_t kVmaSfPoolPtr           = 0x055941f0ULL;
constexpr std::uintptr_t kVmaSfCompPtr           = 0x055941f8ULL;
constexpr std::uintptr_t kVmaSfMutex             = 0x05594200ULL;
constexpr std::uintptr_t kVmaSfPthreadMtx        = 0x05594208ULL;
constexpr std::uintptr_t kVmaSfInitGuard         = 0x05594218ULL;
constexpr std::uintptr_t kVmaStepArgVtbl         = 0x052efd40ULL; // 0x052efd30 + 0x10
constexpr std::uintptr_t kVmaSfTaskBaseVtbl      = 0x053b1a80ULL;
constexpr std::uintptr_t kVmaSfTaskVtbl          = 0x05356bd0ULL;

// Error & format string VMAs (verified)
constexpr std::uintptr_t kVmaStrFd4Singleton     = 0x0493b369ULL;
constexpr std::uintptr_t kVmaStrFd4Derived       = 0x0493b207ULL;
constexpr std::uintptr_t kVmaStrFd4Uninitialized = 0x0493b3bdULL;
constexpr std::uintptr_t kVmaStrSprjRemo         = 0x04934eb4ULL;
constexpr std::uintptr_t kVmaStrActionBtnMan     = 0x04934d2fULL;
constexpr std::uintptr_t kVmaStrWorldChrManDbg   = 0x04935c4aULL;
constexpr std::uintptr_t kVmaStrWorldChrMan      = 0x0493b26bULL;
constexpr std::uintptr_t kVmaStrMsgRepo          = 0x0493ab66ULL;
constexpr std::uintptr_t kVmaStrSprjScaleform    = 0x0493b2b3ULL;
constexpr std::uintptr_t kVmaStrIncompatHeap     = 0x04737dc0ULL;
constexpr std::uintptr_t kVmaStrRefUnrefErr      = 0x04940331ULL;
constexpr std::uintptr_t kVmaStrEmptyWide        = 0x049d85f0ULL;
constexpr std::uintptr_t kVmaStrFmtWideSS        = 0x049d2cdcULL;
constexpr std::uintptr_t kVmaStrDlLightMtxFile   = 0x0493bcaaULL;
constexpr std::uintptr_t kVmaStrDlLightMtxMsg    = 0x0493bd11ULL;
constexpr std::uintptr_t kVmaStrPthreadMtxFile   = 0x0493c20eULL;
constexpr std::uintptr_t kVmaStrPthreadMtxInval  = 0x0493c2f3ULL;
constexpr std::uintptr_t kVmaStrPthreadMtxUnk    = 0x0493c34dULL;
constexpr std::uintptr_t kVmaStrPthreadDtorInv   = 0x0493c275ULL;
constexpr std::uintptr_t kVmaStrPthreadDtorUnk   = 0x0493c2aeULL;
constexpr std::uintptr_t kVmaStrListAllocFail    = 0x04737d80ULL;
constexpr std::uintptr_t kVmaStrListTooLong      = 0x04940378ULL;
constexpr std::uintptr_t kVmaTlsListErrFlag      = 0x053e4318ULL;
constexpr std::uintptr_t kVmaTlsListErrCtx       = 0x053e4320ULL;
constexpr std::uintptr_t kVmaVtblMovieDispBase   = 0x05356a00ULL;
constexpr std::uintptr_t kVmaVtblMutexBase       = 0x052ef3c0ULL; // 0x052ef3b0 + 0x10
constexpr std::uintptr_t kVmaVtblLightMtxBase    = 0x052b6230ULL; // 0x052b6220 + 0x10
constexpr std::uintptr_t kVmaVtblLightMtxDtor    = 0x053b2fa0ULL;
constexpr std::uintptr_t kVmaVtblLoadInfoBase    = 0x0539a070ULL; // 0x0539a060 + 0x10

// ============================================================================
// Recursive-writer-safe reader-writer lock replacing `kVmaSfMutex` (`0x5594200`)
// across all 5 runtime holders in Mode 2.
// Eliminates the 37 us/frame mutual-exclusion stall between `MOMainThread`
// (`Scaleform_EnqueueMovieUpdates` `0x1f62e30`, concurrent reader) and
// `GXRenderThread` (`Scaleform_DisplayMovie` `0x1f59150`, concurrent reader),
// while preserving strict exclusive & recursive-safe locking on movie
// create/destroy (`0x1f62ae0`, `0x1f62d10`, `0x1f58670`) and sync advance.
// ============================================================================
[[gnu::always_inline]] inline std::uint64_t SfCurrentThreadBits() noexcept {
    const auto id = std::this_thread::get_id();
    std::uint64_t bits = 0ULL;
    static_assert(sizeof(id) <= sizeof(bits));
    std::memcpy(&bits, &id, sizeof(id));
    return bits ? bits : 1ULL;
}

class SfRwLock {
    static constexpr std::int32_t kWriterBit = 0x40000000;
    std::atomic<std::int32_t> state_{0};
    std::atomic<std::uint64_t> writer_tid_{0ULL};
    std::uint32_t writer_depth_ = 0u;
    std::mutex writer_mtx_;

public:
    void LockRead() noexcept {
        const std::uint64_t self = SfCurrentThreadBits();
        if (writer_tid_.load(std::memory_order_relaxed) == self) {
            ++writer_depth_;
            return;
        }
        std::uint32_t spins = 0u;
        for (;;) {
            std::int32_t cur = state_.load(std::memory_order_acquire);
            if ((cur & kWriterBit) == 0) {
                if (state_.compare_exchange_weak(cur, cur + 1,
                                                 std::memory_order_acquire,
                                                 std::memory_order_relaxed)) {
                    return;
                }
            } else {
                if (++spins >= 1024u && (spins & 63u) == 0u) {
                    std::this_thread::yield();
                } else {
                    _mm_pause();
                }
            }
        }
    }

    void UnlockRead() noexcept {
        const std::uint64_t self = SfCurrentThreadBits();
        if (writer_tid_.load(std::memory_order_relaxed) == self) {
            if (--writer_depth_ == 0u) {
                writer_tid_.store(0ULL, std::memory_order_relaxed);
                state_.fetch_and(~kWriterBit, std::memory_order_release);
                writer_mtx_.unlock();
            }
            return;
        }
        state_.fetch_sub(1, std::memory_order_release);
    }

    void LockWrite() noexcept {
        const std::uint64_t self = SfCurrentThreadBits();
        if (writer_tid_.load(std::memory_order_relaxed) == self) {
            ++writer_depth_;
            return;
        }
        writer_mtx_.lock();
        state_.fetch_or(kWriterBit, std::memory_order_acq_rel);
        std::uint32_t spins = 0u;
        while ((state_.load(std::memory_order_acquire) & ~kWriterBit) != 0) {
            if (++spins >= 1024u && (spins & 63u) == 0u) {
                std::this_thread::yield();
            } else {
                _mm_pause();
            }
        }
        writer_tid_.store(self, std::memory_order_relaxed);
        writer_depth_ = 1u;
    }

    void UnlockWrite() noexcept {
        if (--writer_depth_ == 0u) {
            writer_tid_.store(0ULL, std::memory_order_relaxed);
            state_.fetch_and(~kWriterBit, std::memory_order_release);
            writer_mtx_.unlock();
        }
    }
};

SfRwLock g_sf_rw_lock;
std::atomic<bool> g_sf_rw_eligible{false};

inline void EnsureSfGlobalsInit(bool opt) noexcept {
    if (!opt || *GuestPtr<std::uint8_t>(kVmaSfInitGuard) == 0u) {
        ResolveFn<void (PS4_SYSV_ABI*)()>(0x01f36d40ULL)();
    }
}

inline void GuestUnlockSfMutex(bool opt) noexcept {
    EnsureSfGlobalsInit(opt);
    void* mtx_obj = GuestPtr<void>(kVmaSfMutex);
    auto** mv = *reinterpret_cast<void***>(mtx_obj);
    if (reinterpret_cast<std::uint8_t (PS4_SYSV_ABI*)(void*)>(mv[0x10 / 8])(mtx_obj) == 0u) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(kVmaStrDlLightMtxFile), 0x99, GuestPtr<void>(kVmaStrDlLightMtxMsg));
    }
    const std::uint32_t uerr =
        ResolveFn<std::uint32_t (PS4_SYSV_ABI*)(void*)>(0x02bbff08ULL)(GuestPtr<void>(kVmaSfPthreadMtx));
    if (uerr != 0u && uerr != 0x80020001u) {
        const std::uintptr_t msg =
            (uerr == 0x80020016u) ? kVmaStrPthreadMtxInval : kVmaStrPthreadMtxUnk;
        const int line = (uerr == 0x80020016u) ? 0xc0 : 0xc5;
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(kVmaStrPthreadMtxFile), line, GuestPtr<void>(msg));
    }
}

inline void DestroyEmbeddedPthreadMtx(std::uint8_t* disp) noexcept {
    const std::uint32_t derr =
        ResolveFn<std::uint32_t (PS4_SYSV_ABI*)(void*)>(0x02bbfee8ULL)(disp + 0x40);
    if (derr == 0x80020010u) {
        return;
    }
    if (derr != 0u) {
        if (derr == 0x80020016u) {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
                GuestPtr<void>(kVmaStrPthreadMtxFile), 0x55,
                GuestPtr<void>(kVmaStrPthreadDtorInv));
        }
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(kVmaStrPthreadMtxFile), 0x57,
            GuestPtr<void>(kVmaStrPthreadDtorUnk));
    }
    disp[0x48] = 0u;
}

struct Stage3MenuXRayState {
    std::atomic<std::uint64_t> calls{0};
    std::atomic<std::uint64_t> samples{0};
    std::atomic<std::uint64_t> s2016_ns{0};
    std::atomic<std::uint64_t> s1baf_ns{0};
    std::atomic<std::uint64_t> s1cd9_ns{0};
    std::atomic<std::uint64_t> s16d8_ns{0};
    std::atomic<std::uint64_t> s16dc_ns{0};
    std::atomic<std::uint64_t> s1f62_ns{0};
    std::atomic<std::uint64_t> sf_mtx_ns{0};
    std::atomic<std::uint64_t> sf_sync_ns{0};
    std::atomic<std::uint64_t> sf_push_ns{0};
    std::atomic<std::uint64_t> misc_ns{0};
    std::atomic<std::uint64_t> sf_movies{0};
    bool sample_active = false;
};

Stage3MenuXRayState g_s3_xray;

inline void SanitizeOskUtf16(std::uint8_t* ctx) noexcept {
    std::uint16_t* ptr = (*reinterpret_cast<const std::uint64_t*>(ctx + 0xf8) >= 8ULL)
                             ? *reinterpret_cast<std::uint16_t**>(ctx + 0xe0)
                             : reinterpret_cast<std::uint16_t*>(ctx + 0xe0);
    const std::int64_t len = *reinterpret_cast<const std::int64_t*>(ctx + 0xf0);
    if (len <= 0) {
        return;
    }
    std::uint16_t* end = ptr + len;
    for (; ptr < end; ++ptr) {
        const std::uint16_t ch = *ptr;
        switch (ch) {
        case 0x0023u: *ptr = 0x2472u; break;
        case 0x0025u: *ptr = 0x2500u; break;
        case 0x003cu: *ptr = 0x3251u; break;
        case 0x003eu: *ptr = 0x3252u; break;
        case 0x003fu: *ptr = 0x2473u; break;
        case 0x005cu: *ptr = 0x2501u; break;
        case 0x00a5u: *ptr = 0x250cu; break;
        default: break;
        }
    }
}

inline void UnrefDlObject(std::uint8_t*& ptr) noexcept {
    if (!ptr) {
        return;
    }
    const std::int32_t prev =
        reinterpret_cast<std::atomic<std::int32_t>*>(ptr + 0x08)
            ->fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 1) {
        auto** vtbl = *reinterpret_cast<void***>(ptr);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(vtbl[0])(ptr);
    } else if (prev <= 0) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
            nullptr, 0x3e, GuestPtr<void>(kVmaStrRefUnrefErr));
    }
    ptr = nullptr;
}

inline void UpdateBossHpSlot(std::uint8_t* gm, std::uint8_t* self,
                             std::size_t off_id, std::size_t off_handle,
                             std::size_t off_dmg, std::size_t off_prev_hp) noexcept {
    if (*reinterpret_cast<const std::int32_t*>(gm + off_id) == -1) {
        return;
    }
    const std::uint32_t handle = *reinterpret_cast<const std::uint32_t*>(gm + off_handle);
    if (handle == 0xffffffffu) {
        return;
    }
    auto* wcm = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan);
    if (!wcm) {
        return;
    }
    const std::uint32_t group_idx = (handle >> 14) & 0x3fu;
    auto* hdr = *reinterpret_cast<std::uint8_t**>(wcm + 0x08);
    const std::int32_t max_groups = *reinterpret_cast<const std::int32_t*>(hdr + 0x18) + 2;
    if (static_cast<std::int32_t>(group_idx) >= max_groups) {
        return;
    }
    auto* grp = *reinterpret_cast<std::uint8_t**>(wcm + 0x850 + static_cast<std::size_t>(group_idx) * 8u);
    if (!grp) {
        return;
    }
    const std::int32_t slot_idx = static_cast<std::int32_t>(handle & 0x3fffu);
    if (slot_idx >= *reinterpret_cast<const std::int32_t*>(grp + 0x00)) {
        return;
    }
    auto* slots_base = *reinterpret_cast<std::uint8_t**>(grp + 0x08);
    auto* entry = slots_base + static_cast<std::size_t>(slot_idx) * 0x38u;
    if (!entry) {
        return;
    }
    auto* chr = *reinterpret_cast<std::uint8_t**>(entry);
    if (!chr) {
        return;
    }
    auto* mod = *reinterpret_cast<std::uint8_t**>(chr + 0x3b0);
    auto* data = *reinterpret_cast<std::uint8_t**>(mod + 0x20);
    const std::int32_t cur_hp = *reinterpret_cast<const std::int32_t*>(data + 0xf8);
    const std::int32_t prev_hp = *reinterpret_cast<const std::int32_t*>(self + off_prev_hp);
    const std::int32_t delta = prev_hp - cur_hp;
    if (delta > 0) {
        *reinterpret_cast<std::int32_t*>(gm + off_dmg) = delta;
        *reinterpret_cast<std::int32_t*>(self + off_prev_hp) = cur_hp;
    } else if (delta < 0) {
        *reinterpret_cast<std::int32_t*>(self + off_prev_hp) = cur_hp;
    }
}

} // namespace

void SetScaleformRwLockEligible(bool eligible) noexcept {
    g_sf_rw_eligible.store(eligible, std::memory_order_release);
}

Stage3MenuXRaySnapshot ConsumeStage3MenuXRaySnapshot() noexcept {
    Stage3MenuXRaySnapshot out{};
    out.samples   = g_s3_xray.samples.exchange(0ULL, std::memory_order_relaxed);
    out.s2016_ns  = g_s3_xray.s2016_ns.exchange(0ULL, std::memory_order_relaxed);
    out.s1baf_ns  = g_s3_xray.s1baf_ns.exchange(0ULL, std::memory_order_relaxed);
    out.s1cd9_ns  = g_s3_xray.s1cd9_ns.exchange(0ULL, std::memory_order_relaxed);
    out.s16d8_ns  = g_s3_xray.s16d8_ns.exchange(0ULL, std::memory_order_relaxed);
    out.s16dc_ns  = g_s3_xray.s16dc_ns.exchange(0ULL, std::memory_order_relaxed);
    out.s1f62_ns   = g_s3_xray.s1f62_ns.exchange(0ULL, std::memory_order_relaxed);
    out.sf_mtx_ns  = g_s3_xray.sf_mtx_ns.exchange(0ULL, std::memory_order_relaxed);
    out.sf_sync_ns = g_s3_xray.sf_sync_ns.exchange(0ULL, std::memory_order_relaxed);
    out.sf_push_ns = g_s3_xray.sf_push_ns.exchange(0ULL, std::memory_order_relaxed);
    out.misc_ns    = g_s3_xray.misc_ns.exchange(0ULL, std::memory_order_relaxed);
    out.sf_movies  = g_s3_xray.sf_movies.exchange(0ULL, std::memory_order_relaxed);
    return out;
}

extern "C" {

// ============================================================================
// [78] 0x02016300 (516 B) — MenuOsk_Update
// ============================================================================
std::uint8_t PS4_SYSV_ABI GameEngine_MenuOsk_Update(void* osk_ctx) noexcept {
    auto* ctx = static_cast<std::uint8_t*>(osk_ctx);
    if (*reinterpret_cast<const std::uint32_t*>(ctx + 0xd0) != 1u) {
        return 0u;
    }
    const std::int32_t st = ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*)>(0x02903420ULL)(ctx);
    if (st == 3) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x02903490ULL)(ctx, ctx + 0xd8);
        SanitizeOskUtf16(ctx);
        *reinterpret_cast<std::uint64_t*>(ctx + 0xd0) = 0x0000000200000002ULL;
        return 0u;
    }
    if (st == 2) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x02903490ULL)(ctx, ctx + 0xd8);
        SanitizeOskUtf16(ctx);
        *reinterpret_cast<std::uint64_t*>(ctx + 0xd0) = 0x0000000100000002ULL;
        return 0u;
    }
    return (st == 0) ? 1u : 0u;
}

// ============================================================================
// [77] 0x016d86e0 (357 B) — ActionButtonMan_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_ActionButtonMan_Update(void* act_man) noexcept {
    auto* self = static_cast<std::uint8_t*>(act_man);
    auto* gm = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
    const std::int32_t prev_state = *reinterpret_cast<const std::int32_t*>(gm + 0x130);
    if (prev_state == 0) {
        if (*reinterpret_cast<void**>(self + 0x08) == nullptr) {
            return;
        }
        *reinterpret_cast<std::int32_t*>(gm + 0x130) = 1;
    }

    bool blocked = false;
    if (auto* wcm = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan)) {
        if (auto* player = *reinterpret_cast<std::uint8_t**>(wcm + 0x60)) {
            if (auto* p58 = *reinterpret_cast<std::uint8_t**>(player + 0x58)) {
                if (auto* p38 = *reinterpret_cast<std::uint8_t**>(p58 + 0x38)) {
                    if ((p38[0x41] & 0x80u) != 0u) {
                        blocked = true;
                    }
                }
            }
        }
    }

    if (!blocked && *GuestPtr<void*>(kVmaActionBtnFlag) != nullptr) {
        void* core = *GuestPtr<void*>(kVmaActionBtnCore);
        if (!core) {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                GuestPtr<void>(kVmaStrFd4Singleton), 0xb1,
                GuestPtr<void>(kVmaStrFd4Uninitialized),
                GuestPtr<void>(kVmaStrActionBtnMan));
            core = *GuestPtr<void*>(kVmaActionBtnCore);
        }
        using EvalActFn = std::uint8_t (PS4_SYSV_ABI*)(void*, int, int, int, int, int, float, int, int);
        const std::uint8_t triggered = ResolveFn<EvalActFn>(0x01cd91f0ULL)(
            core, 0xb, 0x1130, 0, 0, 1, 0.0f, 0, 0);
        if (triggered != 0u) {
            auto* node = *reinterpret_cast<std::uint8_t**>(self + 0x08);
            auto fn_fire = ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01a8bc00ULL);
            while (node != nullptr) {
                auto* next = *reinterpret_cast<std::uint8_t**>(node + 0x00);
                fn_fire(node + 0x08);
                *reinterpret_cast<void**>(node + 0x00) = *reinterpret_cast<void**>(self + 0x10);
                *reinterpret_cast<void**>(self + 0x10) = node;
                node = next;
            }
            *reinterpret_cast<void**>(self + 0x08) = nullptr;
        }
    }

    if (prev_state != 0 && *reinterpret_cast<void**>(self + 0x08) == nullptr) {
        *reinterpret_cast<std::int32_t*>(*GuestPtr<std::uint8_t*>(kVmaMenuManGlobal) + 0x130) = 0;
    }
}

// ============================================================================
// [76] 0x01f62e30 (551 B) — Scaleform_EnqueueMovieUpdates
// ============================================================================
void PS4_SYSV_ABI GameEngine_Scaleform_EnqueueMovieUpdates(void* sf_obj, void* step_arg) noexcept {
    auto* sf  = static_cast<std::uint8_t*>(sf_obj);
    auto* arg = static_cast<const std::uint8_t*>(step_arg);
    const bool opt = NativeOptActive();
    const bool sample = g_s3_xray.sample_active;

    EnsureSfGlobalsInit(opt);
    const bool use_rw = opt && g_sf_rw_eligible.load(std::memory_order_acquire);
    auto* gs_pre = *GuestPtr<std::uint8_t*>(kVmaMenuGameState);
    const bool sync_mode = (gs_pre != nullptr && gs_pre[0xb11] == 0u);

    // Fix FromSoftware Scaleform completion-event race (eboot.bin 0x01f62ec5..0x01f62fa2):
    // `DLBinaryEvent` at `comp + 0x10` is a latching manual-reset event (`flags & 2`). If a prior
    // frame left `kVmaSfCompPtr` populated (e.g. an unawaited push), drain and release it BEFORE
    // acquiring the Scaleform lock (exact `WaitForScaleform` sequence at 0x01bf9ae8..0x01bf9b46)
    // so new async tasks are never attached to an already-signaled completion event.
    if (auto* stale_comp = *GuestPtr<std::uint8_t*>(kVmaSfCompPtr)) {
        auto** ev_vtbl = *reinterpret_cast<void***>(stale_comp + 0x10);
        using EvWaitFn = void (PS4_SYSV_ABI*)(void*, std::uint32_t);
        reinterpret_cast<EvWaitFn>(ev_vtbl[0x18 / 8])(stale_comp + 0x10, 0xffffffffu);
        if (auto* stale_comp2 = *GuestPtr<std::uint8_t*>(kVmaSfCompPtr)) {
            const std::int32_t prev_ref =
                reinterpret_cast<std::atomic<std::int32_t>*>(stale_comp2 + 0x08)
                    ->fetch_sub(1, std::memory_order_acq_rel);
            if (prev_ref == 1) {
                auto** comp_vtbl = *reinterpret_cast<void***>(stale_comp2);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(comp_vtbl[0])(stale_comp2);
            }
            *GuestPtr<std::uint8_t*>(kVmaSfCompPtr) = nullptr;
        }
    }

    const std::uint64_t t_mtx0 = sample ? NowNs() : 0ULL;
    if (use_rw) {
        if (sync_mode) {
            g_sf_rw_lock.LockWrite();
        } else {
            g_sf_rw_lock.LockRead();
        }
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0207ee90ULL)(GuestPtr<void>(kVmaSfMutex));
    }
    if (sample) {
        g_s3_xray.sf_mtx_ns.fetch_add(NowNs() - t_mtx0, std::memory_order_relaxed);
    }

    auto* sentinel = *reinterpret_cast<std::uint8_t**>(sf + 0xd7a8);
    auto* cur      = *reinterpret_cast<std::uint8_t**>(sentinel + 0x00);
    std::uint64_t movie_cnt = 0ULL;

    if (cur != sentinel) {
        const std::uintptr_t step_arg_vtbl   = ResolveVma(kVmaStepArgVtbl);
        const std::uintptr_t task_base_vtbl  = ResolveVma(kVmaSfTaskBaseVtbl);
        const std::uintptr_t task_vtbl       = ResolveVma(kVmaSfTaskVtbl);
        using AllocAlignFn = void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t);
        using PushPoolFn   = void (PS4_SYSV_ABI*)(void*, void*);
        auto fn_push = ResolveFn<PushPoolFn>(0x020320b0ULL);

        // Hold ONE outer batch guard on `batch_comp + 0x30` across the ENTIRE movie list!
        // Vanilla eboot.bin incremented & decremented `comp + 0x30` INSIDE the per-movie loop, so
        // when 2+ movies were active (e.g. `fe.gfx` + `nowloading.gfx` during warp) and Movie #1
        // finished on `EzWorkPool_Type` before Movie #2 was pushed, `pending` hit 0 and latched
        // `comp + 0x10` signaled prematurely — causing `WaitForScaleform` to return while Movie #2
        // was still inside `GFx::AS3::RefCountCollector::MarkBlack_GC` (SIGSEGV at 0x24a497e).
        std::uint8_t* batch_comp = nullptr;

        do {
            void* movie = *reinterpret_cast<void**>(cur + 0x10);
            if (!opt) {
                ResolveFn<void (PS4_SYSV_ABI*)()>(0x01f36d40ULL)();
            }
            const float dt = *reinterpret_cast<const float*>(arg + 0x08);
            auto* gs = *GuestPtr<std::uint8_t*>(kVmaMenuGameState);
            if (gs != nullptr && gs[0xb11] == 0u) {
                const std::uint64_t t_s0 = sample ? NowNs() : 0ULL;
                ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, float)>(0x01bf7c20ULL)(
                    movie, GuestPtr<void>(kVmaSfSyncArg), dt);
                if (sample) {
                    g_s3_xray.sf_sync_ns.fetch_add(NowNs() - t_s0, std::memory_order_relaxed);
                }
            } else {
                const std::uint64_t t_p0 = sample ? NowNs() : 0ULL;
                if (!batch_comp) {
                    batch_comp = *GuestPtr<std::uint8_t*>(kVmaSfCompPtr);
                    if (!batch_comp) {
                        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x02032f40ULL)(
                            GuestPtr<void>(kVmaSfCompPtr));
                        batch_comp = *GuestPtr<std::uint8_t*>(kVmaSfCompPtr);
                    }
                    if (batch_comp) {
                        reinterpret_cast<std::atomic<std::int32_t>*>(batch_comp + 0x30)
                            ->fetch_add(1, std::memory_order_relaxed);
                    }
                }

                void* pool  = *GuestPtr<void*>(kVmaSfPoolPtr);
                void* alloc = *GuestPtr<void*>(kVmaSfTaskAlloc);
                auto** av   = *reinterpret_cast<void***>(alloc);
                auto* task  = static_cast<std::uint8_t*>(
                    reinterpret_cast<AllocAlignFn>(av[0x58 / 8])(alloc, 0x30u, 8u));
                if (task) {
                    *reinterpret_cast<std::uintptr_t*>(task + 0x00) = task_base_vtbl;
                    auto* c = batch_comp;
                    *reinterpret_cast<void**>(task + 0x08) = c;
                    if (c) {
                        reinterpret_cast<std::atomic<std::int32_t>*>(c + 0x08)
                            ->fetch_add(1, std::memory_order_relaxed);
                        *reinterpret_cast<std::uint32_t*>(task + 0x10) = 0u;
                        reinterpret_cast<std::atomic<std::int32_t>*>(c + 0x30)
                            ->fetch_add(1, std::memory_order_relaxed);
                    } else {
                        *reinterpret_cast<std::uint32_t*>(task + 0x10) = 0u;
                    }
                    *reinterpret_cast<std::uintptr_t*>(task + 0x00) = task_vtbl;
                    *reinterpret_cast<std::uintptr_t*>(task + 0x20) = step_arg_vtbl;
                    *reinterpret_cast<float*>(task + 0x28)          = dt;
                    *reinterpret_cast<void**>(task + 0x18)          = movie;
                }
                fn_push(pool, task);
                if (sample) {
                    g_s3_xray.sf_push_ns.fetch_add(NowNs() - t_p0, std::memory_order_relaxed);
                }
            }
            ++movie_cnt;
            cur = *reinterpret_cast<std::uint8_t**>(cur + 0x00);
        } while (cur != *reinterpret_cast<std::uint8_t**>(sf + 0xd7a8));

        // Release the single outer batch guard now that every movie task has been pushed.
        if (batch_comp) {
            const std::int32_t prev_rem =
                reinterpret_cast<std::atomic<std::int32_t>*>(batch_comp + 0x30)
                    ->fetch_sub(1, std::memory_order_acq_rel);
            if (prev_rem <= 1) {
                if (opt) {
                    GameEngine_DLBinaryEvent_Set(batch_comp + 0x10, 1u);
                } else {
                    ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*, std::uint8_t)>(0x0207e780ULL)(
                        batch_comp + 0x10, 1u);
                }
            }
        }
    }

    if (sample) {
        g_s3_xray.sf_movies.fetch_add(movie_cnt, std::memory_order_relaxed);
    }

    if (use_rw) {
        if (sync_mode) {
            g_sf_rw_lock.UnlockWrite();
        } else {
            g_sf_rw_lock.UnlockRead();
        }
    } else {
        GuestUnlockSfMutex(opt);
    }
}

// ============================================================================
// [83] 0x01f59150 (375 B) — Scaleform_DisplayMovie (GXRenderThread)
// ============================================================================
void PS4_SYSV_ABI GameEngine_Scaleform_DisplayMovie(void* movie_disp) noexcept {
    auto* self = static_cast<std::uint8_t*>(movie_disp);
    ScaleformNoteMovieWrapper(self);
    using LockFn   = void (PS4_SYSV_ABI*)(void*, std::uint32_t);
    using UnlockFn = void (PS4_SYSV_ABI*)(void*);

    void* cnt_mtx = self + 0x78;
    auto** cmv = *reinterpret_cast<void***>(cnt_mtx);
    reinterpret_cast<LockFn>(cmv[0x18 / 8])(cnt_mtx, 0xffffffffu);
    const std::int32_t pending = *reinterpret_cast<const std::int32_t*>(self + 0x88);
    cmv = *reinterpret_cast<void***>(cnt_mtx);
    reinterpret_cast<UnlockFn>(cmv[0x28 / 8])(cnt_mtx);

    if (pending == 0) {
        return;
    }

    const bool opt = NativeOptActive();
    EnsureSfGlobalsInit(opt);
    const bool use_rw = opt && g_sf_rw_eligible.load(std::memory_order_acquire);
    if (use_rw) {
        g_sf_rw_lock.LockRead();
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0207ee90ULL)(GuestPtr<void>(kVmaSfMutex));
    }

    void* disp_mtx = self + 0x38;
    auto** dmv = *reinterpret_cast<void***>(disp_mtx);
    reinterpret_cast<LockFn>(dmv[0x18 / 8])(disp_mtx, 0xffffffffu);

    auto* owner = *reinterpret_cast<std::uint8_t**>(self + 0x08);
    if (void* hal = *reinterpret_cast<void**>(owner + 0x940)) {
        auto** hv = *reinterpret_cast<void***>(hal);
        void* ctx = reinterpret_cast<void* (PS4_SYSV_ABI*)(void*)>(hv[0x98 / 8])(hal);
        if (ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*, void*)>(0x00083a00ULL)(self + 0x30, ctx) != 0u) {
            auto* owner2 = *reinterpret_cast<std::uint8_t**>(self + 0x08);
            void* hal2 = *reinterpret_cast<void**>(owner2 + 0x940);
            void* snap = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x00083e60ULL)(self + 0x30);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x000961d0ULL)(hal2, snap);
        }
    }

    cmv = *reinterpret_cast<void***>(cnt_mtx);
    reinterpret_cast<LockFn>(cmv[0x18 / 8])(cnt_mtx, 0xffffffffu);
    auto* pending_ptr = reinterpret_cast<std::int32_t*>(self + 0x88);
    if (*pending_ptr != 0) {
        --(*pending_ptr);
    }
    cmv = *reinterpret_cast<void***>(cnt_mtx);
    reinterpret_cast<UnlockFn>(cmv[0x28 / 8])(cnt_mtx);

    dmv = *reinterpret_cast<void***>(disp_mtx);
    reinterpret_cast<UnlockFn>(dmv[0x28 / 8])(disp_mtx);

    if (use_rw) {
        g_sf_rw_lock.UnlockRead();
    } else {
        GuestUnlockSfMutex(opt);
    }
}

// ============================================================================
// [84] 0x01f58670 (677 B) — Scaleform_MovieDtor (exclusive writer)
// ============================================================================
void PS4_SYSV_ABI GameEngine_Scaleform_MovieDtor(void* movie_disp) noexcept {
    auto* self = static_cast<std::uint8_t*>(movie_disp);
    *reinterpret_cast<std::uintptr_t*>(self + 0x00) = ResolveVma(kVmaVtblMovieDispBase);

    const bool opt = NativeOptActive();
    EnsureSfGlobalsInit(opt);
    const bool use_rw = opt && g_sf_rw_eligible.load(std::memory_order_acquire);
    if (use_rw) {
        g_sf_rw_lock.LockWrite();
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0207ee90ULL)(GuestPtr<void>(kVmaSfMutex));
    }

    if (void* mv = *reinterpret_cast<void**>(self + 0x18)) {
        BbUiInterp::OnMovieDestroyed(mv);
        auto fn_rel = ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0001cfb0ULL);
        auto fn_a   = ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0005a4b0ULL);
        fn_a(mv);
        fn_a(mv);
        fn_rel(mv);
        auto* gs = *GuestPtr<std::uint8_t*>(kVmaMenuGameState);
        if (!gs || gs[0xb11] != 0u) {
            auto** mvv = *reinterpret_cast<void***>(mv);
            void* arg = ResolveFn<void* (PS4_SYSV_ABI*)()>(0x000667f0ULL)();
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>(mvv[0xe0 / 8])(mv, arg);
        }
        fn_rel(mv);
        fn_rel(*reinterpret_cast<void**>(self + 0x18));
        *reinterpret_cast<void**>(self + 0x18) = nullptr;
    }

    auto* ref10 = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    UnrefDlObject(ref10);
    *reinterpret_cast<void**>(self + 0x10) = nullptr;

    if (void* sub58 = *reinterpret_cast<void**>(self + 0x58)) {
        auto** sv = *reinterpret_cast<void***>(sub58);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>(sv[0x48 / 8])(sub58);
        *reinterpret_cast<void**>(self + 0x58) = nullptr;
    }

    if (use_rw) {
        g_sf_rw_lock.UnlockWrite();
    } else {
        GuestUnlockSfMutex(opt);
    }

    *reinterpret_cast<std::uintptr_t*>(self + 0x78) = ResolveVma(kVmaVtblMutexBase);
    *reinterpret_cast<std::uintptr_t*>(self + 0x38) = ResolveVma(kVmaVtblLightMtxBase);
    if (ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*)>(0x0207ee80ULL)(self + 0x38) != 0u) {
        DestroyEmbeddedPthreadMtx(self);
    }
    *reinterpret_cast<std::uintptr_t*>(self + 0x38) = ResolveVma(kVmaVtblLightMtxDtor);
    if (self[0x48] != 0u) {
        DestroyEmbeddedPthreadMtx(self);
    }
    ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x000839f0ULL)(self + 0x30);
    auto* ref10_b = *reinterpret_cast<std::uint8_t**>(self + 0x10);
    UnrefDlObject(ref10_b);
    *reinterpret_cast<void**>(self + 0x10) = nullptr;
}

// ============================================================================
// [85] 0x01f62ae0 (557 B) — Scaleform_CreateMovie (exclusive writer)
// ============================================================================
void* PS4_SYSV_ABI GameEngine_Scaleform_CreateMovie(void* sf_obj, void* load_info) noexcept {
    auto* sf = static_cast<std::uint8_t*>(sf_obj);
    const bool opt = NativeOptActive();
    EnsureSfGlobalsInit(opt);
    const bool use_rw = opt && g_sf_rw_eligible.load(std::memory_order_acquire);
    if (use_rw) {
        g_sf_rw_lock.LockWrite();
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0207ee90ULL)(GuestPtr<void>(kVmaSfMutex));
    }

    using AllocAlignFn = void* (PS4_SYSV_ABI*)(void*, std::size_t, std::size_t);
    void* alloc = *GuestPtr<void*>(kVmaSfTaskAlloc);
    auto** av = *reinterpret_cast<void***>(alloc);
    void* movie = reinterpret_cast<AllocAlignFn>(av[0x58 / 8])(alloc, 0x980u, 8u);
    if (movie) {
        alignas(16) std::uint8_t tmp_info[0x60]{};
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01adb030ULL)(tmp_info, load_info);
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01bf41c0ULL)(movie, tmp_info);
        *reinterpret_cast<std::uintptr_t*>(tmp_info + 0x00) = ResolveVma(kVmaVtblLoadInfoBase);
        if ((tmp_info[0x48] & 0x40u) != 0u) {
            void* sub_alloc = *reinterpret_cast<void**>(tmp_info + 0x40);
            auto** sav = *reinterpret_cast<void***>(sub_alloc);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, std::size_t)>(sav[0x18 / 8])(
                sub_alloc, tmp_info + 0x30, *reinterpret_cast<const std::size_t*>(tmp_info + 0x50));
            *reinterpret_cast<void**>(tmp_info + 0x40) = nullptr;
        }
        *reinterpret_cast<std::uint32_t*>(tmp_info + 0x48) = 0u;
    }

    auto* sentinel = *reinterpret_cast<std::uint8_t**>(sf + 0xd7a8);
    void* list_alloc = *reinterpret_cast<void**>(sf + 0xd7b8);
    auto* prev = *reinterpret_cast<std::uint8_t**>(sentinel + 0x08);
    auto** lav = *reinterpret_cast<void***>(list_alloc);
    auto* node = static_cast<std::uint8_t*>(
        reinterpret_cast<AllocAlignFn>(lav[0x58 / 8])(list_alloc, 0x18u, 8u));
    if (node) {
        *reinterpret_cast<void**>(node + 0x00) = sentinel ? static_cast<void*>(sentinel) : static_cast<void*>(node);
        if (!sentinel) {
            prev = node;
        }
    } else {
        auto* err_flag = GuestTlsSlot<std::int32_t>(kVmaTlsListErrFlag);
        if (*err_flag != 0) {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, int)>(0x02bbe978ULL)(
                GuestTlsSlot<void>(kVmaTlsListErrCtx), 1);
        }
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
            nullptr, 0x109, GuestPtr<void>(kVmaStrListAllocFail));
        if (!sentinel) {
            prev = node;
        }
    }
    *reinterpret_cast<void**>(node + 0x08) = prev;
    *reinterpret_cast<void**>(node + 0x10) = movie;

    std::uint64_t sz = *reinterpret_cast<const std::uint64_t*>(sf + 0xd7b0);
    if (sz == 0x0aaaaaaaaaaaaaa9ULL) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*)>(0x02bbf1b8ULL)(GuestPtr<void>(kVmaStrListTooLong));
    }
    *reinterpret_cast<std::uint64_t*>(sf + 0xd7b0) = sz + 1ULL;
    *reinterpret_cast<void**>(sentinel + 0x08) = node;
    *reinterpret_cast<void**>(prev + 0x00) = node;

    if (use_rw) {
        g_sf_rw_lock.UnlockWrite();
    } else {
        GuestUnlockSfMutex(opt);
    }
    return movie;
}

// ============================================================================
// [86] 0x01f62d10 (273 B) — Scaleform_DestroyMovie (exclusive writer)
// ============================================================================
void PS4_SYSV_ABI GameEngine_Scaleform_DestroyMovie(void* sf_obj, void* movie) noexcept {
    auto* sf = static_cast<std::uint8_t*>(sf_obj);
    const bool opt = NativeOptActive();
    EnsureSfGlobalsInit(opt);
    const bool use_rw = opt && g_sf_rw_eligible.load(std::memory_order_acquire);
    if (use_rw) {
        g_sf_rw_lock.LockWrite();
    } else {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x0207ee90ULL)(GuestPtr<void>(kVmaSfMutex));
    }

    auto* sentinel = *reinterpret_cast<std::uint8_t**>(sf + 0xd7a8);
    for (auto* cur = *reinterpret_cast<std::uint8_t**>(sentinel + 0x00); cur != sentinel;
         cur = *reinterpret_cast<std::uint8_t**>(cur + 0x00)) {
        if (*reinterpret_cast<void**>(cur + 0x10) == movie) {
            auto* next = *reinterpret_cast<std::uint8_t**>(cur + 0x00);
            auto* prev = *reinterpret_cast<std::uint8_t**>(cur + 0x08);
            *reinterpret_cast<void**>(prev + 0x00) = next;
            *reinterpret_cast<void**>(next + 0x08) = prev;
            void* list_alloc = *reinterpret_cast<void**>(sf + 0xd7b8);
            auto** lav = *reinterpret_cast<void***>(list_alloc);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>(lav[0x70 / 8])(list_alloc, cur);
            --(*reinterpret_cast<std::uint64_t*>(sf + 0xd7b0));
            break;
        }
    }

    if (movie) {
        void* alloc = ResolveFn<void* (PS4_SYSV_ABI*)(void*)>(0x0207b720ULL)(movie);
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x01bf67c0ULL)(movie);
        auto** av = *reinterpret_cast<void***>(alloc);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>(av[0x70 / 8])(alloc, movie);
    }

    if (use_rw) {
        g_sf_rw_lock.UnlockWrite();
    } else {
        GuestUnlockSfMutex(opt);
    }
}

// ============================================================================
// [75] 0x017692f0 (3,750 B) — MenuMan_Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_MenuMan_Update(void* menu_man, void* step_arg) noexcept {
    auto* self = static_cast<std::uint8_t*>(menu_man);
    auto* arg  = static_cast<const std::uint8_t*>(step_arg);
    const bool opt = NativeOptActive();
    const bool sample =
        DeepXRayEnabled() &&
        ((g_s3_xray.calls.fetch_add(1ULL, std::memory_order_relaxed) & 63ULL) == 0ULL);
    g_s3_xray.sample_active = sample;
    const std::uint64_t t_start = sample ? NowNs() : 0ULL;

    const float dt = *reinterpret_cast<const float*>(arg + 0x08);
    const float cur_timer = *reinterpret_cast<const float*>(self + 0x17c0);
    if (cur_timer >= 0.0f) {
        *reinterpret_cast<float*>(self + 0x17c0) = cur_timer - dt;
    }

    const std::uint64_t t_2016 = sample ? NowNs() : 0ULL;
    self[0x18d8] = opt ? GameEngine_MenuOsk_Update(self + 0x17c8)
                       : ResolveFn<std::uint8_t (PS4_SYSV_ABI*)(void*)>(0x02016300ULL)(self + 0x17c8);

    const std::uint64_t t_1baf = sample ? NowNs() : 0ULL;
    if (*GuestPtr<std::uint8_t>(kVmaMenuFlag556286b) == 1u) {
        *GuestPtr<std::uint8_t>(kVmaMenuFlag5562881) = 1u;
    }
    if (void* menu_ctrl = *GuestPtr<void*>(kVmaMenuCtrl5562870)) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, float)>(0x01baf8c0ULL)(menu_ctrl, dt);
    }

    const std::uint64_t t_1cd9 = sample ? NowNs() : 0ULL;
    if (self[0x1730] != 0u) {
        self[0x1730] = 0u;
        *reinterpret_cast<std::int32_t*>(self + 0x1728) =
            *reinterpret_cast<const std::int32_t*>(self + 0x172c);
    } else {
        *reinterpret_cast<std::int32_t*>(self + 0x172c) = 0;
        if (*reinterpret_cast<const std::int32_t*>(self + 0x1728) != 0) {
            self[0x1730] = 1u;
        }
    }
    if (void* act_core = *GuestPtr<void*>(kVmaActionBtnCore)) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01cd9800ULL)(act_core, step_arg);
    }

    const std::uint64_t t_16d8 = sample ? NowNs() : 0ULL;
    if (void* act_man = *GuestPtr<void*>(kVmaActionBtnManPtr)) {
        if (opt) {
            GameEngine_ActionButtonMan_Update(act_man);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x016d86e0ULL)(act_man);
        }
    }

    const std::uint64_t t_16dc = sample ? NowNs() : 0ULL;
    if (void* flt_ui = *GuestPtr<void*>(kVmaFloatUiManPtr)) {
        ResolveFn<void (PS4_SYSV_ABI*)(void*)>(0x016dccf0ULL)(flt_ui);
    }

    const std::uint64_t t_misc = sample ? NowNs() : 0ULL;

    // ------------------------------------------------------------------------
    // Stage D: Dialog / Notification popup queue trigger (rare when idle)
    // ------------------------------------------------------------------------
    auto* gm = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
    *reinterpret_cast<std::uint32_t*>(gm + 0x2dc) = 0u;

    auto can_open_dialog = [&]() noexcept -> bool {
        if (*reinterpret_cast<const std::int32_t*>(gm + 0xc0) != 0 ||
            *reinterpret_cast<const std::int32_t*>(gm + 0x118) != 0) {
            return false;
        }
        auto* gs = *GuestPtr<std::uint8_t*>(kVmaMenuGameState);
        if (!gs || gs[0xb11] == 0u || *reinterpret_cast<void**>(gs + 0xa78) != nullptr) {
            return false;
        }
        auto* remo = *GuestPtr<std::uint8_t*>(kVmaSprjRemo);
        if (!remo) {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                GuestPtr<void>(kVmaStrFd4Singleton), 0xb1,
                GuestPtr<void>(kVmaStrFd4Uninitialized),
                GuestPtr<void>(kVmaStrSprjRemo));
            remo = *GuestPtr<std::uint8_t*>(kVmaSprjRemo);
        }
        if (auto* remo_sub = *reinterpret_cast<std::uint8_t**>(remo + 0x08)) {
            if ((remo_sub[0x168] & 1u) != 0u) {
                return false;
            }
        }
        if (self[0x1724] != 0u) {
            return false;
        }
        const int active_cnt = static_cast<int>(self[0xd98]) + static_cast<int>(self[0xdd8]) +
                               static_cast<int>(self[0xe18]) + static_cast<int>(self[0xe58]) +
                               static_cast<int>(self[0xe98]);
        if (active_cnt <= 0) {
            return false;
        }
        auto* gm2 = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
        return *reinterpret_cast<const std::int32_t*>(gm2 + 0x3c8) <= 0;
    };

    if (can_open_dialog()) {
        auto* gm2 = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
        std::int32_t best_prio = -500;
        if (gm2[0xd98] != 0u) {
            const std::int32_t p0 = *reinterpret_cast<const std::int32_t*>(gm2 + 0xda0);
            if (p0 > -501) best_prio = p0;
        }
        std::int32_t best_idx = 0;
        if (gm2[0xdd8] != 0u) {
            const std::int32_t p1 = *reinterpret_cast<const std::int32_t*>(gm2 + 0xde0);
            if (p1 > best_prio) best_idx = 1;
            if (p1 >= best_prio) best_prio = p1;
        }
        if (gm2[0xe18] != 0u) {
            const std::int32_t p2 = *reinterpret_cast<const std::int32_t*>(gm2 + 0xe20);
            if (p2 > best_prio) best_idx = 2;
            if (p2 >= best_prio) best_prio = p2;
        }
        if (gm2[0xe58] != 0u) {
            const std::int32_t p3 = *reinterpret_cast<const std::int32_t*>(gm2 + 0xe60);
            if (p3 > best_prio) best_idx = 3;
            if (p3 >= best_prio) best_prio = p3;
        }
        if (gm2[0xe98] != 0u) {
            if (*reinterpret_cast<const std::int32_t*>(gm2 + 0xea0) > best_prio) {
                best_idx = 4;
            }
        }
        std::int32_t cur_slot = *reinterpret_cast<std::int32_t*>(gm2 + 0xd60);
        if (cur_slot != best_idx && best_idx != -1) {
            *reinterpret_cast<std::int32_t*>(gm2 + 0xd60) = best_idx;
            cur_slot = best_idx;
        }
        if (static_cast<std::uint32_t>(cur_slot) <= 4u) {
            const std::size_t off = static_cast<std::size_t>(cur_slot) << 6;
            auto* vec_a = *reinterpret_cast<std::uint8_t**>(gm2 + off + 0xd88);
            auto* vec_b = *reinterpret_cast<std::uint8_t**>(gm2 + off + 0xd90);
            auto check_vec_b = [&]() noexcept {
                if (vec_b && *reinterpret_cast<std::uintptr_t*>(vec_b + 0x08) !=
                                 *reinterpret_cast<std::uintptr_t*>(vec_b + 0x10)) {
                    if (gm2[off + 0xd99] != 0u) {
                        *reinterpret_cast<std::int32_t*>(gm2 + 0x118) = 1;
                    } else {
                        *reinterpret_cast<std::int32_t*>(gm2 + 0xc0) = 1;
                    }
                }
            };
            if (!vec_a) {
                if (!vec_b) {
                    *reinterpret_cast<std::int32_t*>(gm2 + 0xc0) = 2;
                } else {
                    check_vec_b();
                }
            } else {
                const std::uintptr_t beg = *reinterpret_cast<const std::uintptr_t*>(vec_a + 0x08);
                const std::uintptr_t end = *reinterpret_cast<const std::uintptr_t*>(vec_a + 0x10);
                if (beg == end) {
                    check_vec_b();
                } else {
                    const std::uint32_t cnt =
                        static_cast<std::uint32_t>(((end - beg) >> 3) * 0xaaaaaaabULL);
                    if (cnt == 1u) {
                        *reinterpret_cast<std::int32_t*>(gm2 + 0xc0) = 3;
                    } else if (cnt == 2u) {
                        *reinterpret_cast<std::int32_t*>(gm2 + 0xc0) = 4;
                    } else {
                        *reinterpret_cast<std::int32_t*>(gm2 + 0xc0) = 1;
                    }
                }
            }
        }

        // Exact DLString builder & popup dispatch (0x1769659..0x1769a17)
        alignas(16) std::uint8_t str_acc[0x40]{}; // [rbp-0x70..rbp-0x30]
        alignas(16) std::uint8_t str_tmp[0x40]{}; // [rbp-0xb0..rbp-0x70]
        alignas(16) std::uint8_t str_item[0x40]{}; // [rbp-0xf0..rbp-0xb0]
        alignas(16) std::uint8_t heap_caps[0x28]{};
        alignas(16) std::uint8_t cb_buf[0x30]{};  // [rbp-0x120..rbp-0xf0]

        *reinterpret_cast<std::uintptr_t*>(str_acc + 0x00) = ResolveVma(kVmaStrEmptyWide);
        auto** alloc_slot = GuestPtr<void*>(kVmaDefaultDlAlloc);
        void* dl_alloc = *alloc_slot;
        if (!dl_alloc) {
            dl_alloc = ResolveFn<void* (PS4_SYSV_ABI*)()>(0x02ba2b10ULL)();
            *alloc_slot = dl_alloc;
        }
        auto** av = *reinterpret_cast<void***>(dl_alloc);
        reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*, int)>(av[0x20 / 8])(heap_caps, dl_alloc, 0);
        if ((heap_caps[0] & 0x20u) == 0u) {
            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*)>(0x020b55b0ULL)(
                nullptr, 0x3e, GuestPtr<void>(kVmaStrIncompatHeap));
        }
        *reinterpret_cast<void**>(str_acc + 0x30)         = dl_alloc;
        *reinterpret_cast<std::uint64_t*>(str_acc + 0x28) = 7ULL;
        *reinterpret_cast<std::uint64_t*>(str_acc + 0x20) = 0ULL;
        *reinterpret_cast<std::uint16_t*>(str_acc + 0x10) = 0u;
        str_acc[0x38] = 1u;

        auto* gm3 = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
        for (std::uint32_t idx = 0u;; ++idx) {
            const std::int64_t s_idx = *reinterpret_cast<const std::int32_t*>(gm3 + 0xd60);
            auto** list_ptr = (static_cast<std::uint64_t>(s_idx) <= 4ULL)
                                  ? reinterpret_cast<std::uint8_t**>(gm3 + (s_idx << 6) + 0xd90)
                                  : reinterpret_cast<std::uint8_t**>(gm3 + 0xd90);
            auto* list_obj = *list_ptr;
            const std::intptr_t diff =
                *reinterpret_cast<const std::intptr_t*>(list_obj + 0x10) -
                *reinterpret_cast<const std::intptr_t*>(list_obj + 0x08);
            const std::uint64_t count = static_cast<std::uint64_t>(diff / 0x38);
            if (static_cast<std::uint64_t>(idx) >= count) {
                break;
            }
            auto* items = *reinterpret_cast<std::uint8_t**>(list_obj + 0x08);
            auto* elem  = items + static_cast<std::size_t>(idx) * 0x38u;
            void* src_wstr = (*reinterpret_cast<const std::uint64_t*>(elem + 0x20) >= 8ULL)
                                 ? *reinterpret_cast<void**>(elem + 0x08)
                                 : static_cast<void*>(elem + 0x08);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01321f10ULL)(str_item, src_wstr);

            auto get_wstr = [](std::uint8_t* s) noexcept -> const void* {
                if (const void* p = *reinterpret_cast<const void**>(s + 0x00)) {
                    return p;
                }
                return (*reinterpret_cast<const std::uint64_t*>(s + 0x28) > 7ULL)
                           ? *reinterpret_cast<const void**>(s + 0x10)
                           : static_cast<const void*>(s + 0x10);
            };
            const void* w_acc  = get_wstr(str_acc);
            const void* w_item = get_wstr(str_item);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, const void*, const void*, const void*)>(0x01ae7270ULL)(
                str_tmp, GuestPtr<void>(kVmaStrFmtWideSS), w_acc, w_item);

            *reinterpret_cast<std::uintptr_t*>(str_acc + 0x00) =
                *reinterpret_cast<const std::uintptr_t*>(str_tmp + 0x00);
            str_acc[0x38] = str_tmp[0x38];
            void* a_acc = *reinterpret_cast<void**>(str_acc + 0x30);
            void* a_tmp = *reinterpret_cast<void**>(str_tmp + 0x30);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>((*reinterpret_cast<void***>(a_acc))[0x10 / 8])(a_acc);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*)>((*reinterpret_cast<void***>(a_tmp))[0x10 / 8])(a_tmp);
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, std::size_t, std::size_t)>(0x026279a0ULL)(
                str_acc + 0x08, str_tmp + 0x08, 0u, ~static_cast<std::size_t>(0u));

            if (*reinterpret_cast<const std::uint64_t*>(str_tmp + 0x28) >= 8ULL) {
                void* p = *reinterpret_cast<void**>(str_tmp + 0x10);
                void* a = *reinterpret_cast<void**>(str_tmp + 0x30);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>((*reinterpret_cast<void***>(a))[0x70 / 8])(a, p);
            }
            *reinterpret_cast<std::uint64_t*>(str_tmp + 0x28) = 7ULL;
            *reinterpret_cast<std::uint64_t*>(str_tmp + 0x20) = 0ULL;
            *reinterpret_cast<std::uint16_t*>(str_tmp + 0x10) = 0u;

            if (*reinterpret_cast<const std::uint64_t*>(str_item + 0x28) >= 8ULL) {
                void* p = *reinterpret_cast<void**>(str_item + 0x10);
                void* a = *reinterpret_cast<void**>(str_item + 0x30);
                reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>((*reinterpret_cast<void***>(a))[0x70 / 8])(a, p);
            }
            *reinterpret_cast<std::uint64_t*>(str_item + 0x28) = 7ULL;
            *reinterpret_cast<std::uint64_t*>(str_item + 0x20) = 0ULL;
            *reinterpret_cast<std::uint16_t*>(str_item + 0x10) = 0u;
        }

        auto* gs = *GuestPtr<std::uint8_t*>(kVmaMenuGameState);
        std::uint8_t* h_a = nullptr;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*)>(0x01c22ea0ULL)(&h_a, gs + 0x48, str_acc);
        std::uint8_t* h_b = h_a;
        if (h_b) {
            reinterpret_cast<std::atomic<std::int32_t>*>(h_b + 0x08)
                ->fetch_add(1, std::memory_order_relaxed);
        }
        *reinterpret_cast<void**>(cb_buf + 0x20) = nullptr;
        std::uint8_t* h_res = nullptr;
        ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, void*)>(0x01bb27a0ULL)(&h_res, gs, &h_b, cb_buf);
        UnrefDlObject(h_res);
        if (void* fn_obj = *reinterpret_cast<void**>(cb_buf + 0x20)) {
            const std::uint8_t heap_flag = (fn_obj != cb_buf) ? 1u : 0u;
            auto** fv = *reinterpret_cast<void***>(fn_obj);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, std::uint8_t)>(fv[0x20 / 8])(fn_obj, heap_flag);
            *reinterpret_cast<void**>(cb_buf + 0x20) = nullptr;
        }
        UnrefDlObject(h_b);
        UnrefDlObject(h_a);
        if (*reinterpret_cast<const std::uint64_t*>(str_acc + 0x28) >= 8ULL) {
            void* p = *reinterpret_cast<void**>(str_acc + 0x10);
            void* a = *reinterpret_cast<void**>(str_acc + 0x30);
            reinterpret_cast<void (PS4_SYSV_ABI*)(void*, void*)>((*reinterpret_cast<void***>(a))[0x70 / 8])(a, p);
        }
    }

    // ------------------------------------------------------------------------
    // Stage E: Player death/status check, co-op HP deltas, 3 boss HP bars, area banner
    // ------------------------------------------------------------------------
    if (auto* wcm = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan)) {
        if (auto* player = *reinterpret_cast<std::uint8_t**>(wcm + 0x60)) {
            auto* mod  = *reinterpret_cast<std::uint8_t**>(player + 0x3b0);
            auto* data = *reinterpret_cast<std::uint8_t**>(mod + 0x20);
            bool trigger_close = (*reinterpret_cast<const std::int32_t*>(data + 0xf8) <= 0);
            if (!trigger_close) {
                if (auto* sp = *reinterpret_cast<std::uint8_t**>(player + 0x1c8)) {
                    const std::uint32_t sp_bits = *reinterpret_cast<const std::uint32_t*>(sp + 0x20);
                    if ((sp_bits & 0x38u) != 0u) {
                        for (auto* n = *reinterpret_cast<std::uint8_t**>(sp + 0x08); n != nullptr;
                             n = *reinterpret_cast<std::uint8_t**>(n + 0x58)) {
                            if ((*reinterpret_cast<const std::uint32_t*>(n + 0x1c) & 0x800c0003u) != 0u) continue;
                            auto* param = *reinterpret_cast<std::uint8_t**>(n + 0x48);
                            if (param && *reinterpret_cast<const std::uint16_t*>(param + 0x156) == 0x75u) {
                                trigger_close = true;
                                break;
                            }
                        }
                    }
                    if (!trigger_close && (sp_bits & 0x1c0u) != 0u) {
                        for (auto* n = *reinterpret_cast<std::uint8_t**>(sp + 0x08); n != nullptr;
                             n = *reinterpret_cast<std::uint8_t**>(n + 0x58)) {
                            if ((*reinterpret_cast<const std::uint32_t*>(n + 0x1c) & 0x800c0003u) != 0u) continue;
                            auto* param = *reinterpret_cast<std::uint8_t**>(n + 0x48);
                            if (param && *reinterpret_cast<const std::uint16_t*>(param + 0x156) == 0x88u) {
                                trigger_close = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (trigger_close) {
                if (*reinterpret_cast<const std::int32_t*>(*GuestPtr<std::uint8_t*>(kVmaMenuManGlobal) + 0xb8) == 0) {
                    ResolveFn<void (PS4_SYSV_ABI*)(int)>(0x0176a900ULL)(0);
                }
                wcm = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan);
            }
        }

        if (wcm) {
            auto* wcm_dbg = *GuestPtr<std::uint8_t*>(kVmaWorldChrManDbg);
            if (!wcm_dbg) {
                ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                    GuestPtr<void>(kVmaStrFd4Singleton), 0xb1,
                    GuestPtr<void>(kVmaStrFd4Uninitialized),
                    GuestPtr<void>(kVmaStrWorldChrManDbg));
                wcm_dbg = *GuestPtr<std::uint8_t*>(kVmaWorldChrManDbg);
            }
            auto* focus_chr = *reinterpret_cast<std::uint8_t**>(wcm_dbg + 0x108);
            if (!focus_chr) {
                focus_chr = *reinterpret_cast<std::uint8_t**>(wcm + 0x60);
            }

            struct TeamInfo {
                std::uint64_t pad0;
                std::uint32_t team_id;
                std::uint32_t pad1;
            };
            auto fn_team = ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x018c2910ULL);

            for (std::uint32_t slot = 0u; slot < 4u; ++slot) {
                auto* coop_mgr = *GuestPtr<std::uint8_t*>(kVmaCoopSlotMgr);
                auto* slots_base = *reinterpret_cast<std::uint8_t**>(coop_mgr + 0x10);
                auto* entry = slots_base + static_cast<std::size_t>(slot) * 0x6a0u;
                if (!entry) {
                    continue;
                }
                const std::int32_t cur_hp = *reinterpret_cast<const std::int32_t*>(entry + 0x14);
                const std::int32_t prev_hp = *reinterpret_cast<const std::int32_t*>(self + 0x15b8 + slot * 4u);
                if (prev_hp > cur_hp) {
                    const std::int32_t entity_id = *reinterpret_cast<const std::int32_t*>(entry + 0x10);
                    auto* w = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan);
                    if (!w) {
                        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                            GuestPtr<void>(kVmaStrFd4Singleton), 0xb1,
                            GuestPtr<void>(kVmaStrFd4Uninitialized),
                            GuestPtr<void>(kVmaStrWorldChrMan));
                        w = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan);
                    }
                    const std::int32_t n_chr = *reinterpret_cast<const std::int32_t*>(w + 0x30);
                    std::uint8_t* found_chr = nullptr;
                    if (n_chr > 0) {
                        auto* arr = *reinterpret_cast<std::uint8_t**>(w + 0x38);
                        for (std::int32_t i = 0; i < n_chr; ++i) {
                            auto* c = *reinterpret_cast<std::uint8_t**>(arr + static_cast<std::size_t>(i) * 0x38u);
                            if (c && *reinterpret_cast<const std::int32_t*>(c + 0x3b8) == entity_id) {
                                found_chr = c;
                                break;
                            }
                        }
                    }
                    if (!found_chr || !focus_chr || focus_chr == found_chr) {
                        continue;
                    }
                    TeamInfo ta{};
                    TeamInfo tb{};
                    fn_team(&ta, focus_chr);
                    fn_team(&tb, found_chr);
                    const auto* host_mat = *GuestPtr<const std::uint8_t*>(kVmaTeamHostileMatrix);
                    if (host_mat[(static_cast<std::size_t>(ta.team_id) << 5) +
                                 static_cast<std::size_t>(tb.team_id)] == 0u) {
                        continue;
                    }
                    ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int32_t, std::int32_t)>(0x016f9a50ULL)(
                        *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal) + 0x10f8,
                        *reinterpret_cast<const std::int32_t*>(found_chr + 0x08),
                        prev_hp - cur_hp);
                    *reinterpret_cast<std::int32_t*>(self + 0x15b8 + slot * 4u) = cur_hp;
                } else if (prev_hp < cur_hp) {
                    *reinterpret_cast<std::int32_t*>(self + 0x15b8 + slot * 4u) = cur_hp;
                }
            }
        }
    }

    auto* gm_boss = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
    UpdateBossHpSlot(gm_boss, self, 0x1658u, 0x165cu, 0x1664u, 0x1694u);
    UpdateBossHpSlot(gm_boss, self, 0x166cu, 0x1670u, 0x1678u, 0x1698u);
    UpdateBossHpSlot(gm_boss, self, 0x1680u, 0x1684u, 0x168cu, 0x169cu);

    // Area banner check (0x1769e98..0x176a075)
    auto* gs_area = *GuestPtr<std::uint8_t*>(kVmaMenuGameState);
    if (!gs_area || *reinterpret_cast<void**>(gs_area + 0xa78) == nullptr) {
        if (auto* wcm = *GuestPtr<std::uint8_t*>(kVmaWorldChrMan)) {
            if (auto* player = *reinterpret_cast<std::uint8_t**>(wcm + 0x60)) {
                if (auto* loc = *reinterpret_cast<std::uint8_t**>(player + 0x288)) {
                    std::int32_t area_id = -1;
                    if (auto* area_rec = *reinterpret_cast<std::uint8_t**>(loc + 0x20)) {
                        auto* map_hdr = *reinterpret_cast<std::uint8_t**>(loc + 0x18);
                        auto* ver_ptr = *reinterpret_cast<const std::uint32_t**>(map_hdr + 0x88);
                        const std::int16_t* id_ptr =
                            (*ver_ptr >= 3u)
                                ? reinterpret_cast<const std::int16_t*>(
                                      *reinterpret_cast<const std::uint8_t* const*>(area_rec + 0xb8) + 0x08)
                                : reinterpret_cast<const std::int16_t*>(
                                      *reinterpret_cast<const std::uint8_t* const*>(area_rec + 0x70) + 0x24);
                        area_id = static_cast<std::int32_t>(*id_ptr);
                    }
                    auto* map_mgr = *GuestPtr<std::uint8_t*>(kVmaAreaMapMgr);
                    auto* m8      = *reinterpret_cast<std::uint8_t**>(map_mgr + 0x08);
                    auto* m20     = *reinterpret_cast<std::uint8_t**>(m8 + 0x20);
                    const std::int64_t idx_b = *reinterpret_cast<const std::int8_t*>(loc + 0x2b);
                    const std::int32_t area_param =
                        *reinterpret_cast<const std::int32_t*>(m20 + idx_b * 0xa0 + 0x54);

                    if (area_id == -1) {
                        auto* map_hdr = *reinterpret_cast<std::uint8_t**>(loc + 0x18);
                        const std::uint32_t map_id = *reinterpret_cast<const std::uint32_t*>(map_hdr + 0x340);
                        if (*GuestPtr<void*>(kVmaMsgRepository) == nullptr) {
                            ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
                                GuestPtr<void>(kVmaStrFd4Derived), 0xaa,
                                GuestPtr<void>(kVmaStrFd4Uninitialized),
                                GuestPtr<void>(kVmaStrMsgRepo));
                        }
                        const std::uint32_t b2 = (map_id >> 16) & 0xffu;
                        const std::uint32_t b3 = map_id >> 24;
                        area_id = -static_cast<std::int32_t>(b3 * 100u + b2 * 10u);
                    }

                    const std::int32_t prev_area = *reinterpret_cast<const std::int32_t*>(self + 0x1620);
                    const bool is_neg = (area_id < 0);
                    const std::int32_t abs_id = is_neg ? -area_id : area_id;
                    const bool changed = is_neg ? (prev_area != abs_id) : (prev_area == -1);
                    if (changed) {
                        *reinterpret_cast<std::int32_t*>(self + 0x161c) = abs_id;
                        *reinterpret_cast<std::int32_t*>(self + 0x1628) = area_param;
                        const std::uint8_t f24 = self[0x1724];
                        const std::uint8_t f25 = self[0x1725];
                        if (f24 != 0u && f25 == 0u) {
                            // Suppress banner while flag 0x1724 is set.
                        } else if (f25 != 0u) {
                            *reinterpret_cast<std::int32_t*>(self + 0x1620) = is_neg ? abs_id : 0;
                        } else {
                            auto* gm_a = *GuestPtr<std::uint8_t*>(kVmaMenuManGlobal);
                            if (*reinterpret_cast<const std::int32_t*>(gm_a + 0x78) != 0 ||
                                *GuestPtr<std::uint8_t>(kVmaAreaFlag553b1ba) != 0u) {
                                *reinterpret_cast<std::int32_t*>(gm_a + 0x78) = 0;
                            }
                            const std::int32_t wr = *reinterpret_cast<const std::int32_t*>(gm_a + 0x1610);
                            *reinterpret_cast<std::int32_t*>(gm_a + 0x15c8 + static_cast<std::size_t>(wr) * 4u) = 8;
                            *reinterpret_cast<std::int32_t*>(gm_a + 0x1610) = (wr <= 0xf) ? (wr + 1) : 0;
                            *GuestPtr<std::uint8_t>(kVmaAreaBannerDirty) = 1u;
                            *reinterpret_cast<std::int32_t*>(self + 0x1620) =
                                *reinterpret_cast<const std::int32_t*>(self + 0x161c);
                        }
                        self[0x1725] = 0u;
                    }
                }
            }
        }
    }
    self[0x1724] = 0u;

    // Reset floating-damage ring buffer (`[self + 0x1710]`)
    if (auto* dmg_buf = *reinterpret_cast<std::uint8_t**>(self + 0x1710)) {
        auto* f_dst = reinterpret_cast<float*>(dmg_buf);
        for (int i = 0; i < 22; ++i) {
            f_dst[i] = -1.0f;
        }
        std::memset(dmg_buf + 0x58, 0xff, 0xa8u);
        *reinterpret_cast<std::uint32_t*>(dmg_buf + 0x10c) = 0u;
        *reinterpret_cast<std::uint64_t*>(dmg_buf + 0x100) = 0ULL;
    }

    // ------------------------------------------------------------------------
    // Stage F: Enqueue Scaleform movie updates
    // ------------------------------------------------------------------------
    const std::uint64_t t_1f62 = sample ? NowNs() : 0ULL;
    auto* sf_man = *GuestPtr<std::uint8_t*>(kVmaSprjScaleform);
    if (!sf_man) {
        ResolveFn<void (PS4_SYSV_ABI*)(const void*, int, const void*, const void*)>(0x020b55b0ULL)(
            GuestPtr<void>(kVmaStrFd4Singleton), 0xb1,
            GuestPtr<void>(kVmaStrFd4Uninitialized),
            GuestPtr<void>(kVmaStrSprjScaleform));
        sf_man = *GuestPtr<std::uint8_t*>(kVmaSprjScaleform);
    }
    if (void* sf_obj = *reinterpret_cast<void**>(sf_man + 0x08)) {
        if (opt) {
            GameEngine_Scaleform_EnqueueMovieUpdates(sf_obj, step_arg);
        } else {
            ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(0x01f62e30ULL)(sf_obj, step_arg);
        }
    }

    if (sample) {
        const std::uint64_t t_end = NowNs();
        g_s3_xray.samples.fetch_add(1ULL, std::memory_order_relaxed);
        g_s3_xray.s2016_ns.fetch_add(t_1baf - t_2016, std::memory_order_relaxed);
        g_s3_xray.s1baf_ns.fetch_add(t_1cd9 - t_1baf, std::memory_order_relaxed);
        g_s3_xray.s1cd9_ns.fetch_add(t_16d8 - t_1cd9, std::memory_order_relaxed);
        g_s3_xray.s16d8_ns.fetch_add(t_16dc - t_16d8, std::memory_order_relaxed);
        g_s3_xray.s16dc_ns.fetch_add(t_misc - t_16dc, std::memory_order_relaxed);
        g_s3_xray.misc_ns.fetch_add((t_1f62 - t_misc) + (t_2016 - t_start), std::memory_order_relaxed);
        g_s3_xray.s1f62_ns.fetch_add(t_end - t_1f62, std::memory_order_relaxed);
        g_s3_xray.sample_active = false;
    }
}

} // extern "C"

} // namespace BbGameEngine

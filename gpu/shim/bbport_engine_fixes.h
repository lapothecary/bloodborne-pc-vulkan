// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Engine Correctness & Polish Fixes
// File: gpu/shim/bbport_engine_fixes.h
//
// Seals three verified Bloodborne v1.09 (CUSA03173) engine fixes:
//   1. Havok AI NavMesh changed-faces reallocation UAF fix (sub_1dca7d0):
//      defers freeing outgrown face/data tables until the main-thread frame
//      boundary so concurrent character threads never read recycled blocks.
//   2. Area light angles Intel/Xeon rsqrtps NaN/Inf & drift fix (17 inlined
//      asinf/acosf sites + sub_22e0860 angle writeback at 0x22e0ac5): clamps
//      1 < |x| <= +inf to +/-1 (preserving NaN) and keeps GParam angles intact.
//   3. Distant Characters Smooth animation rate (WorldChrManDbg 0x0553e880
//      +0x24): lifts the 10-character every-frame cap in solo play so distant
//      on-screen enemies animate every frame instead of stepping at half rate,
//      automatically restoring stock 10 whenever another player joins the world.
// ============================================================================
#pragma once

#include <array>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <vector>

namespace BbEngineFixes {

// ---- 1. Havok AI NavMesh changed-faces deferred free (sub_1dca7d0) ----
namespace NavFaces {

inline constexpr std::uint64_t kFacesCallVma = 0x1dca85dull; // call 0x419100 (hkArrayUtil::_reserveMore)
inline constexpr std::uint64_t kDoubleFnVma  = 0x0419100ull;
inline constexpr std::uint64_t kDataCallVma  = 0x1dca8d5ull; // call 0x419040 (hkArrayUtil::_reserve)
inline constexpr std::uint64_t kReserveFnVma = 0x0419040ull;

inline constexpr std::array<std::uint8_t, 5> kExpectedFacesCall = {0xe8, 0x9e, 0xe8, 0x64, 0xfe};
inline constexpr std::array<std::uint8_t, 5> kExpectedDataCall  = {0xe8, 0x66, 0xe7, 0x64, 0xfe};

/// Exact Havok hkArray<T> header (16 bytes).
struct Table {
    std::uint64_t data;
    std::int32_t count;
    std::uint32_t capacity; // bit 31 (kNotOwn) => array does not own `data`
};
static_assert(sizeof(Table) == 16);

inline constexpr std::uint32_t kNotOwn = 0x80000000u;
inline constexpr std::uint32_t kPlaces = 0x3fffffffu;
inline constexpr std::size_t kAllocFreeVtblOff = 0x28u; // hkMemoryAllocator::blockFree(self, ptr, bytes)

[[nodiscard]] constexpr bool Owns(const Table& t) noexcept {
    return t.data != 0ull && (t.capacity & kNotOwn) == 0u;
}

struct Block {
    std::uint64_t allocator;
    std::uint64_t data;
    std::uint32_t bytes;
};

/// Thread-safe queue of outgrown NavMesh face/data blocks deferred until frame end.
class OutgrownQueue {
public:
    static constexpr std::size_t kMaxQueued = 4096u;

    /// Marks `t`'s current buffer as non-owned (`kNotOwn`) and queues it for deferred release.
    /// Returns false if `t` does not own its buffer, has zero capacity, or the queue is full.
    bool Keep(std::uint64_t allocator, Table& t, std::uint32_t elem_bytes) noexcept {
        if (!Owns(t) || elem_bytes == 0u) {
            return false;
        }
        const std::uint32_t places = t.capacity & kPlaces;
        if (places == 0u) {
            return false;
        }
        const std::lock_guard<std::mutex> lk(mu_);
        if (blocks_.size() >= kMaxQueued) {
            return false;
        }
        blocks_.push_back(Block{allocator, t.data, places * elem_bytes});
        t.capacity |= kNotOwn;
        any_.store(true, std::memory_order_release);
        return true;
    }

    /// Drains all queued blocks at a main-thread frame boundary and invokes `release(block)` on each.
    template <class ReleaseFn>
    std::size_t LetGo(ReleaseFn&& release) {
        if (!any_.load(std::memory_order_acquire)) {
            return 0u;
        }
        std::vector<Block> local;
        {
            const std::lock_guard<std::mutex> lk(mu_);
            local.swap(blocks_);
            any_.store(false, std::memory_order_relaxed);
        }
        for (const Block& b : local) {
            release(b);
        }
        return local.size();
    }

    [[nodiscard]] bool HasPending() const noexcept {
        return any_.load(std::memory_order_relaxed);
    }

private:
    std::mutex mu_;
    std::vector<Block> blocks_;
    std::atomic<bool> any_{false};
};

} // namespace NavFaces

// ---- 2. Area Light Angles Intel/Xeon rsqrtps NaN/Inf & drift fix ----
namespace LightAngles {

struct Site {
    std::uint32_t vma;
    std::uint8_t xmm;
};

/// All 17 inlined asinf/acosf sites that take `|x|` via `vmovd eax, xmmX; and eax, 0x7fffffff;
/// vmovd xmm1, eax` before dividing by `sqrt(1.0000001 - |x|)`. Verified 17/17 in eboot.bin.
inline constexpr Site kSites[] = {
    {0x20b5340u, 0u}, // asinf
    {0x20b53d0u, 0u}, // acosf
    {0x223eb98u, 0u}, // GX light bank update (sub_223ea40)
    {0x223fbbdu, 0u}, {0x2240dc7u, 0u},
    {0x22dd1b7u, 0u},
    {0x22dd6a4u, 0u}, {0x22dd898u, 0u}, {0x22dd9aau, 0u},
    {0x22ddc39u, 0u}, {0x22ddf82u, 0u}, {0x22de33eu, 0u}, {0x22de419u, 5u},
    {0x22e0a19u, 0u}, // light set update (sub_22e0860)
    {0x22e3574u, 0u}, {0x22e5f6fu, 0u}, {0x22e632fu, 0u},
};

inline constexpr std::size_t kSiteBytes = 13u;
inline constexpr std::size_t kStubBytes = 66u;

/// sub_22e0860 angle writeback (`vmovss [r14+rbx+0x70], xmm1; vmovss [r14+rbx+0x74], xmm0`).
/// Replaced with two 7-byte NOPs so area lights keep their GParam angles without drifting.
inline constexpr std::uint64_t kWritebackVma = 0x22e0ac5ull;
inline constexpr std::array<std::uint8_t, 14> kExpectedWriteback = {
    0xc4, 0xc1, 0x7a, 0x11, 0x4c, 0x1e, 0x70,
    0xc4, 0xc1, 0x7a, 0x11, 0x44, 0x1e, 0x74,
};
inline constexpr std::array<std::uint8_t, 14> kNopWriteback = {
    0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00,
    0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00,
};

/// Mask preserving lane 0's sign bit and keeping lanes 1..3 intact when clamping |x| > 1 to 1.0f.
alignas(16) inline constexpr std::uint32_t kKeepSignMask[4] = {
    0x80000000u, ~0u, ~0u, ~0u,
};

inline void SiteExpectedBytes(std::uint8_t xmm, std::uint8_t (&out)[kSiteBytes]) noexcept {
    constexpr std::uint8_t kBase[kSiteBytes] = {
        0xc5, 0xf9, 0x7e, 0xc0, 0x25, 0xff, 0xff, 0xff, 0x7f, 0xc5, 0xf9, 0x6e, 0xc8,
    };
    std::memcpy(out, kBase, sizeof(out));
    out[3] = static_cast<std::uint8_t>(out[3] | (xmm << 3));
}

inline bool EncodeRel32(std::uint64_t from_end, std::uint64_t to, std::uint8_t* out) noexcept {
    const std::int64_t d = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from_end);
    if (d < INT32_MIN || d > INT32_MAX) {
        return false;
    }
    const auto v = static_cast<std::int32_t>(d);
    std::memcpy(out, &v, 4u);
    return true;
}

/// Emits the 66-byte clamp stub for `xmm` (0..7) at runtime address `stub_addr`.
/// Clamps `1.0f < |x| <= +inf` to `copysign(1.0f, x)` while leaving `|x| <= 1.0f` and NaN untouched.
inline std::size_t EmitStub(std::uint8_t* out, std::uint64_t stub_addr, std::uint8_t xmm,
                            std::uint64_t keep_mask_addr, std::uint64_t resume_addr,
                            const void* clamp_counter) noexcept {
    if (xmm > 7u) {
        return 0u;
    }
    std::size_t n = 0u;
    const auto put = [&](std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t b : bytes) {
            out[n++] = b;
        }
    };
    const auto reg = static_cast<std::uint8_t>(xmm << 3);
    const auto src = static_cast<std::uint8_t>(0xf8u - (xmm << 3));
    const auto counter_addr = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(clamp_counter));

    put({0xc5, 0xf9, 0x7e, static_cast<std::uint8_t>(0xc0u | reg)}); // vmovd eax, xmmX
    put({0x25, 0xff, 0xff, 0xff, 0x7f});                             // and eax, 0x7fffffff
    put({0x3d, 0x00, 0x00, 0x80, 0x3f});                             // cmp eax, 1.0f
    put({0x76, 41u});                                                // jbe same
    put({0x3d, 0x00, 0x00, 0x80, 0x7f});                             // cmp eax, +inf
    put({0x77, 34u});                                                // ja  same (preserve NaN)
    put({0x48, 0xb8});                                               // movabs rax, clamp_counter
    std::memcpy(out + n, &counter_addr, 8u);
    n += 8u;
    put({0xf0, 0xff, 0x00});                                         // lock inc dword [rax]
    put({0xb8, 0x00, 0x00, 0x80, 0x3f});                             // mov eax, 1.0f
    put({0xc5, 0xf9, 0x6e, 0xc8});                                   // vmovd xmm1, eax
    put({0xc5, src, 0x54, static_cast<std::uint8_t>(0x05u | reg)});  // vandps xmmX, xmmX, [rip+kKeep]
    if (!EncodeRel32(stub_addr + n + 4u, keep_mask_addr, out + n)) {
        return 0u;
    }
    n += 4u;
    put({0xc5, src, 0x56, static_cast<std::uint8_t>(0xc1u | reg)});  // vorps xmmX, xmmX, xmm1
    put({0xc5, 0xf9, 0x6e, 0xc8});                                   // same: vmovd xmm1, eax
    put({0xe9});                                                     // jmp resume_addr
    if (!EncodeRel32(stub_addr + n + 4u, resume_addr, out + n)) {
        return 0u;
    }
    n += 4u;
    return n;
}

inline bool EmitJump(std::uint8_t (&out)[kSiteBytes], std::uint64_t site_addr,
                     std::uint64_t stub_addr) noexcept {
    constexpr std::uint8_t kJump[kSiteBytes] = {
        0xe9, 0, 0, 0, 0, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    std::memcpy(out, kJump, sizeof(out));
    return EncodeRel32(site_addr + 5u, stub_addr, out + 1u);
}

} // namespace LightAngles

// ---- 3. Distant Characters Smooth Animation Rate (WorldChrManDbg +0x24) ----
namespace DistantChr {

inline constexpr std::uint64_t kWorldChrManDbgVma      = 0x0553e880ull; // WorldChrManDbg*
inline constexpr std::uint64_t kWorldChrManVma         = 0x0553e878ull; // WorldChrMan*
inline constexpr std::uint64_t kSprjSessionManagerVma  = 0x05540290ull; // SprjSessionManager*
inline constexpr std::uint64_t kNearestEveryFrameOff   = 0x24ull;       // s32 (vanilla = 10)

inline constexpr std::int32_t kGame  = 10;
inline constexpr std::int32_t kEvery = 100000;

/// Smooth distant characters apply strictly in solo play; with any other player connected
/// (phantom/invader/session member), stock nearest-10 network priority ranking is preserved.
[[nodiscard]] constexpr bool WantEveryFrame(bool setting_smooth,
                                            std::uint32_t other_players) noexcept {
    return setting_smooth && other_players == 0u;
}

/// Trades stock 10 <-> smooth 100000 without overwriting custom debug/mod values.
[[nodiscard]] constexpr std::int32_t ComputeNearestCount(std::int32_t current,
                                                         bool want_every) noexcept {
    if (want_every) {
        return current == kGame ? kEvery : current;
    }
    return current == kEvery ? kGame : current;
}

} // namespace DistantChr

/// Installs NavFaces UAF protection, LightAngles Intel NaN/drift fix, and DistantChr state.
void PatchImage(unsigned char* image, std::uint64_t size);

/// Called once per frame on the main thread between updates (from TickMainThreadTools):
/// frees any outgrown NavMesh face/data blocks and syncs WorldChrManDbg+0x24.
void OnFrameBoundary() noexcept;

/// True when any deferred NavMesh block or DistantChr tick needs main-thread attention.
/// (Fast-path check; DistantChr always ticks cheaply on live worlds.)
bool NeedsFrameTick() noexcept;

} // namespace BbEngineFixes

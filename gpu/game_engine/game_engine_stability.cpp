// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Stability & Crash-Guard Hooks (C++20)
// File: gpu/game_engine/game_engine_stability.cpp
//
// Zero host TLS (`+0 B` PT_TLS). All VMAs are relative to `eboot.bin` base
// (`g_ge_image_base`) and verified against `out/boot.bin`.
// ============================================================================

#include "game_engine/game_engine_stability.h"
#include "game_engine/game_engine_runtime.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

extern "C" bool BbLookupMappedEnd(std::uint64_t address, std::uintptr_t& out_end);

namespace BbGameEngine {

namespace {

inline bool EnvEnabledDefaultOn(const char* name) noexcept {
    const char* v = std::getenv(name);
    return !(v && v[0] == '0' && v[1] == '\0');
}

inline std::uint64_t Rd64(std::uintptr_t addr) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
    return v;
}

inline std::uint32_t Rd32(std::uintptr_t addr) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(v));
    return v;
}

inline std::uint8_t Rd8(std::uintptr_t addr) noexcept {
    return *reinterpret_cast<const std::uint8_t*>(addr);
}

inline void Wr64(std::uintptr_t addr, std::uint64_t v) noexcept {
    std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(v));
}

inline void Wr32(std::uintptr_t addr, std::uint32_t v) noexcept {
    std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(v));
}

/// Checks whether `[addr, addr + size)` lies in readable guest memory (either
/// within the loaded `eboot.bin` image or a mapped guest arena region).
inline bool GuestReadable(std::uintptr_t addr, std::size_t size) noexcept {
    if (addr < 0x10000ULL || size == 0u) {
        return false;
    }
    const std::uintptr_t img_lo = g_ge_image_base;
    const std::uintptr_t img_hi = img_lo + 0x06000000ULL;
    if (addr >= img_lo && addr < img_hi && size <= (img_hi - addr)) {
        return true;
    }
    std::uintptr_t mapped_end = 0;
    return BbLookupMappedEnd(static_cast<std::uint64_t>(addr), mapped_end) &&
           mapped_end > addr && size <= (mapped_end - addr);
}

inline bool InGuestText(std::uintptr_t addr) noexcept {
    const std::uintptr_t lo = g_ge_image_base;
    const std::uintptr_t hi = g_ge_image_base + 0x050d96dcULL;
    return addr >= lo && addr < hi;
}

// ============================================================================
// C1 — FMOD Ex 4.44.50 Master Sound Ring UAF Crash Guard (`0x00dab3a0`)
// ============================================================================
// When `SoundI::release` (`0xdbe120`) releases a multi-subsound stream (e.g.
// voice banks during area transitions), it asks its shared subsound object
// (`+0xb0`, whose own `+0xb0` points to itself) to release itself, ignores
// refusal when flags `0x20|0x100|0x200` are set, and unconditionally calls
// `MemPool::free` (`0xdbe682` -> `0xdab3a0`) while the subsound is still
// linked in the master sound group ring (`+0x1d0`). Any subsequent sound
// linked beside it writes into reallocated heap memory.
// ============================================================================

constexpr std::uintptr_t kVmaFmodMemPoolFree = 0x00dab3a0ULL;
constexpr std::uintptr_t kVmaFmodSharedFreeRet = 0x00dbe687ULL;
constexpr std::uintptr_t kVmaFmodCritPtr = 0x0546d260ULL;
constexpr std::uintptr_t kVmaFmodCritEnter = 0x00d1acd0ULL;
constexpr std::uintptr_t kVmaFmodCritLeave = 0x00d1acf0ULL;

// SoundI class vtables (SampleSoftware, SoundI, bank Sample, Stream).
constexpr std::uintptr_t kVmaFmodSoundVtables[4] = {
    0x052d7640ULL,
    0x052d7840ULL,
    0x052d7a30ULL,
    0x052d7c30ULL,
};

constexpr std::uintptr_t kFmodOffFlags = 0x50u;
constexpr std::uintptr_t kFmodOffShared = 0xb0u;
constexpr std::uintptr_t kFmodOffParent = 0xc0u;
constexpr std::uintptr_t kFmodOffOpenState = 0x1c0u;
constexpr std::uintptr_t kFmodOffNode = 0x1d0u;
constexpr std::uintptr_t kFmodOffStreamSample = 0x238u;
constexpr std::uint32_t kFmodRefusingFlags = 0x20u | 0x100u | 0x200u;
constexpr std::uint32_t kFmodOpenStateError = 2u;

std::atomic<std::uint64_t> g_fmod_ring_unlinked{0};
std::atomic<std::uint64_t> g_fmod_ring_orphaned{0};

inline bool IsFmodSoundVtable(std::uintptr_t vptr) noexcept {
    const std::uintptr_t base = g_ge_image_base;
    return vptr == (base + kVmaFmodSoundVtables[0]) ||
           vptr == (base + kVmaFmodSoundVtables[1]) ||
           vptr == (base + kVmaFmodSoundVtables[2]) ||
           vptr == (base + kVmaFmodSoundVtables[3]);
}

inline bool FmodSoundLinked(std::uintptr_t obj) noexcept {
    const std::uintptr_t node = obj + kFmodOffNode;
    const std::uintptr_t next = static_cast<std::uintptr_t>(Rd64(node));
    const std::uintptr_t prev = static_cast<std::uintptr_t>(Rd64(node + 8u));
    if (static_cast<std::uintptr_t>(Rd64(node + 16u)) != obj || next == node || prev == node) {
        return false;
    }
    if (!GuestReadable(next, 16u) || !GuestReadable(prev, 8u)) {
        return false;
    }
    return static_cast<std::uintptr_t>(Rd64(next + 8u)) == node &&
           static_cast<std::uintptr_t>(Rd64(prev)) == node;
}

inline bool FmodSoundUnlink(std::uintptr_t obj) noexcept {
    if (!FmodSoundLinked(obj)) {
        return false;
    }
    const std::uintptr_t node = obj + kFmodOffNode;
    const std::uintptr_t next = static_cast<std::uintptr_t>(Rd64(node));
    const std::uintptr_t prev = static_cast<std::uintptr_t>(Rd64(node + 8u));
    Wr64(prev, next);
    Wr64(next + 8u, prev);
    Wr64(node, node);
    Wr64(node + 8u, node);
    Wr64(node + 16u, 0ULL);
    return true;
}

inline bool FmodRefusedShared(std::uintptr_t obj) noexcept {
    return static_cast<std::uintptr_t>(Rd64(obj + kFmodOffShared)) == obj &&
           (Rd32(obj + kFmodOffFlags) & kFmodRefusingFlags) != 0u;
}

inline void FmodOrphanSubsound(std::uintptr_t obj) noexcept {
    Wr64(obj + kFmodOffParent, 0ULL);
    Wr64(obj + kFmodOffShared, 0ULL);
    Wr64(obj + kFmodOffStreamSample, 0ULL);
    Wr32(obj + kFmodOffOpenState, kFmodOpenStateError);
}

// ============================================================================
// C2 — GX Dynamic Vertex Frame Pool Borrow (`0x01067f60`)
// ============================================================================
// Stock `sub_1067f60` stores the borrowed pool entry in shared `ctx+0x120`
// instead of a stack local and never releases the entry when `kCanUse` or
// `kBegin` returns an error. Under multithreaded calls on the same context,
// concurrent threads clobber `ctx+0x120` (null deref in `kEnd`) or leak
// entries until the pool deadlocks.
// ============================================================================

constexpr std::uintptr_t kVmaGxPoolOf = 0x01057350ULL;
constexpr std::uintptr_t kVmaGxPrepare = 0x01049890ULL;
constexpr std::uintptr_t kVmaGxYield = 0x0207f970ULL;
constexpr std::uintptr_t kVmaGxAcquire = 0x01056920ULL;
constexpr std::uintptr_t kVmaGxRelease = 0x01056990ULL;
constexpr std::uintptr_t kVmaGxKindOf = 0x0216a7c0ULL;
constexpr std::uintptr_t kVmaGxCanUse = 0x02165150ULL;
constexpr std::uintptr_t kVmaGxBegin = 0x02169c30ULL;
constexpr std::uintptr_t kVmaGxHandOver = 0x01049860ULL;
constexpr std::uintptr_t kVmaGxEnd = 0x02169eb0ULL;

std::atomic<std::uint64_t> g_gx_pool_clobbered{0};
std::atomic<std::uint64_t> g_gx_pool_err_released{0};

inline void GxFramePoolGiveBack(void* pool, std::uint8_t* ctx, std::uint8_t* entry) noexcept {
    auto* cur = *reinterpret_cast<std::uint8_t**>(ctx + 0x120u);
    if (cur != entry) {
        const std::uint64_t n = g_gx_pool_clobbered.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8u) {
            std::printf("[GxFramePool] Saved ctx=0x%llx entry=0x%llx (ctx+0x120 clobbered to 0x%llx)\n",
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ctx)),
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(entry)),
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(cur)));
        }
    }
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*)>(kVmaGxRelease)(pool, entry);
    *reinterpret_cast<std::uint8_t**>(ctx + 0x120u) = nullptr;
}

// ============================================================================
// C3 — Scaleform 4 HUD Movie-Lock, Null-Layout Guard, Destrand & FontSet Fix
// ============================================================================

constexpr std::uintptr_t kVmaSfAdvanceJob = 0x01f58e50ULL;
constexpr std::uintptr_t kVmaSfHudUpdate = 0x01bf7c20ULL;
constexpr std::uintptr_t kVmaSfTextUpdateTransform = 0x0012d5e0ULL;
constexpr std::uintptr_t kVmaSfTextHandleChanges = 0x0012df80ULL;
constexpr std::uintptr_t kVmaSfContextCapture = 0x00084c20ULL;
constexpr std::uintptr_t kVmaSfFontSetRemoveAlt = 0x023d6a80ULL;
constexpr std::uintptr_t kVmaSfMovieRelease = 0x0001cfb0ULL;

// Guest PLT stubs (verified in out/boot.bin).
constexpr std::uintptr_t kVmaPltPthreadMutexLock = 0x02bbe598ULL;
constexpr std::uintptr_t kVmaPltPthreadMutexUnlock = 0x02bbe5a8ULL;
constexpr std::uintptr_t kVmaPltSceMutexTrylock = 0x02bc0cb8ULL;
constexpr std::uintptr_t kVmaPltSceMutexUnlock = 0x02bbff08ULL;

constexpr std::uintptr_t kSfWrapperMovie = 0x18u;
constexpr std::uintptr_t kSfWrapperMutex = 0x40u;
constexpr std::uintptr_t kSfHudItemMovie = 0x20u;

// Scaleform 4 EntryPage / Snapshot / TreeText / TreeCacheNode layout.
constexpr std::uintptr_t kSfPageMask = ~std::uintptr_t{0xfffu};
constexpr std::uintptr_t kSfPageSnapshot = 0x18u;
constexpr std::uintptr_t kSfPageDisplay = 0x28u;
constexpr std::uintptr_t kSfPageEntries = 0x38u;
constexpr std::uintptr_t kSfEntrySize = 56u;
constexpr std::uint32_t kSfEntriesPerPage = 72u;
constexpr std::uintptr_t kSfTableData = 0x28u;
constexpr std::uintptr_t kSfSnapshotContext = 0x10u;
constexpr std::uintptr_t kSfSnapshotPropagate = 0x40u;
constexpr std::uintptr_t kSfEntryPropagate = 0x28u;
constexpr std::uintptr_t kSfContextLockObj = 0x70u;
constexpr std::uintptr_t kSfContextActive = 0xd0u;
constexpr std::uintptr_t kSfContextCaptured = 0xd8u;

constexpr std::uintptr_t kSfTextLayout = 0x98u;
constexpr std::uintptr_t kSfNodeRoot = 0x18u;
constexpr std::uintptr_t kSfNodeEntry = 0x20u;
constexpr std::uintptr_t kSfNodeFlags = 0x44u;
constexpr std::uintptr_t kSfNodeNext = 0x48u;
constexpr std::uintptr_t kSfRootPending = 0xa0u;
constexpr std::uintptr_t kSfRootInUpdate = 0xaau;
constexpr std::uint32_t kSfUpdateLayoutPart = 0x1u;
constexpr std::uint32_t kSfChangeTextLayout = 0x400u;
constexpr std::uint32_t kSfNodeRetransform = 0x10000u;
constexpr std::uint32_t kSfNodePending = 0x80000000u;

constexpr int kSfWrapperTableSize = 128;
struct SfWrapperEntry {
    std::atomic<std::uintptr_t> movie{0};
    std::atomic<std::uintptr_t> wrapper{0};
};
SfWrapperEntry g_sf_wrappers[kSfWrapperTableSize];
std::atomic<int> g_sf_wrappers_hi{0};

template <std::uint64_t Vma, typename Fn>
[[gnu::always_inline]] inline Fn CachedStabilityTrampoline() noexcept {
    static std::atomic<void*> cached{nullptr};
    void* fn = cached.load(std::memory_order_acquire);
    if (!fn) [[unlikely]] {
        fn = GetOriginalTrampolineByVma(Vma);
        if (fn) {
            cached.store(fn, std::memory_order_release);
        }
    }
    return reinterpret_cast<Fn>(fn);
}

inline bool SfWrapperStale(std::uintptr_t movie, std::uintptr_t wrapper) noexcept {
    return !wrapper || !GuestReadable(wrapper + kSfWrapperMovie, 8u) ||
           static_cast<std::uintptr_t>(Rd64(wrapper + kSfWrapperMovie)) != movie;
}

inline SfWrapperEntry* SfFindMovie(std::uintptr_t movie) noexcept {
    const int hi = g_sf_wrappers_hi.load(std::memory_order_acquire);
    for (int i = 0; i < hi; ++i) {
        if (g_sf_wrappers[i].movie.load(std::memory_order_acquire) == movie) {
            return &g_sf_wrappers[i];
        }
    }
    return nullptr;
}

inline void SfNoteWrapperAddr(std::uintptr_t wrapper) noexcept {
    if (!wrapper) {
        return;
    }
    static std::atomic<std::uintptr_t> s_last_wrapper{0};
    static std::atomic<std::uintptr_t> s_last_movie{0};
    if (!GuestReadable(wrapper + kSfWrapperMovie, 8u)) {
        return;
    }
    const std::uintptr_t movie = static_cast<std::uintptr_t>(Rd64(wrapper + kSfWrapperMovie));
    if (!movie) {
        return;
    }
    if (s_last_wrapper.load(std::memory_order_relaxed) == wrapper &&
        s_last_movie.load(std::memory_order_relaxed) == movie) [[likely]] {
        return;
    }
    if (SfWrapperEntry* e = SfFindMovie(movie)) {
        if (e->wrapper.load(std::memory_order_relaxed) != wrapper) {
            e->wrapper.store(wrapper, std::memory_order_release);
        }
        s_last_wrapper.store(wrapper, std::memory_order_relaxed);
        s_last_movie.store(movie, std::memory_order_relaxed);
        return;
    }
    for (int i = 0; i < kSfWrapperTableSize; ++i) {
        std::uintptr_t expected = 0;
        if (g_sf_wrappers[i].movie.load(std::memory_order_relaxed) == 0 &&
            g_sf_wrappers[i].movie.compare_exchange_strong(expected, movie,
                                                           std::memory_order_acq_rel)) {
            g_sf_wrappers[i].wrapper.store(wrapper, std::memory_order_release);
            int cur_hi = g_sf_wrappers_hi.load(std::memory_order_relaxed);
            while (cur_hi < i + 1 &&
                   !g_sf_wrappers_hi.compare_exchange_weak(cur_hi, i + 1, std::memory_order_release,
                                                           std::memory_order_relaxed)) {}
            s_last_wrapper.store(wrapper, std::memory_order_relaxed);
            s_last_movie.store(movie, std::memory_order_relaxed);
            return;
        }
    }
    for (int i = 0; i < kSfWrapperTableSize; ++i) {
        std::uintptr_t old = g_sf_wrappers[i].movie.load(std::memory_order_acquire);
        if (!old || !SfWrapperStale(old, g_sf_wrappers[i].wrapper.load(std::memory_order_acquire))) {
            continue;
        }
        if (g_sf_wrappers[i].movie.compare_exchange_strong(old, movie,
                                                           std::memory_order_acq_rel)) {
            g_sf_wrappers[i].wrapper.store(wrapper, std::memory_order_release);
            s_last_wrapper.store(wrapper, std::memory_order_relaxed);
            s_last_movie.store(movie, std::memory_order_relaxed);
            return;
        }
    }
}

inline std::uint32_t SfEntryIndex(std::uintptr_t entry) noexcept {
    const std::uintptr_t page = entry & kSfPageMask;
    const std::uint32_t q = static_cast<std::uint32_t>((entry - (page + kSfPageEntries)) >> 3);
    return q * 0xb6db6db7u;
}

inline std::uintptr_t SfEntryData(std::uintptr_t entry, std::uintptr_t which) noexcept {
    if (!GuestReadable(entry, 8u)) {
        return 0;
    }
    const std::uintptr_t page = entry & kSfPageMask;
    if (entry < page + kSfPageEntries) {
        return 0;
    }
    const std::uint32_t idx = SfEntryIndex(entry);
    if (idx >= kSfEntriesPerPage || !GuestReadable(page, kSfPageEntries)) {
        return 0;
    }
    const std::uintptr_t table = static_cast<std::uintptr_t>(Rd64(page + which));
    const std::uintptr_t slot = table + kSfTableData + static_cast<std::uintptr_t>(idx) * 8u;
    if (!table || !GuestReadable(slot, 8u)) {
        return 0;
    }
    return static_cast<std::uintptr_t>(Rd64(slot) & ~std::uint64_t{1});
}

inline std::uintptr_t SfEntryContext(std::uintptr_t entry) noexcept {
    const std::uintptr_t page = entry & kSfPageMask;
    if (!GuestReadable(page, kSfPageEntries)) {
        return 0;
    }
    const std::uintptr_t snap = static_cast<std::uintptr_t>(Rd64(page + kSfPageSnapshot));
    if (!snap || !GuestReadable(snap + kSfSnapshotContext, 8u)) {
        return 0;
    }
    return static_cast<std::uintptr_t>(Rd64(snap + kSfSnapshotContext));
}

inline bool SfIsEntryLink(std::uintptr_t link, std::uintptr_t snap) noexcept {
    if (link < kSfEntryPropagate + 0x10000ULL) {
        return false;
    }
    const std::uintptr_t entry = link - kSfEntryPropagate;
    const std::uintptr_t page = entry & kSfPageMask;
    if (entry < page + kSfPageEntries ||
        ((entry - (page + kSfPageEntries)) % kSfEntrySize) != 0u ||
        ((entry - (page + kSfPageEntries)) / kSfEntrySize) >= kSfEntriesPerPage) {
        return false;
    }
    return GuestReadable(page, kSfPageEntries) &&
           static_cast<std::uintptr_t>(Rd64(page + kSfPageSnapshot)) == snap &&
           GuestReadable(link, 16u);
}

inline int SfRestrandEntry(std::uintptr_t entry, std::uintptr_t snap) noexcept {
    constexpr int kMax = 64;
    const std::uintptr_t link = entry + kSfEntryPropagate;
    if (!snap || !GuestReadable(link, 16u) || !GuestReadable(snap + kSfSnapshotPropagate, 16u)) {
        return 0;
    }
    const std::uintptr_t live = snap + kSfSnapshotPropagate;
    if (Rd64(link) == 0ULL) {
        return 0;
    }
    std::uintptr_t members[2 * kMax + 1];
    int n = 0;
    members[n++] = link;
    std::uintptr_t ends[2] = {0, 0};
    for (int dir = 0; dir < 2; ++dir) {
        std::uintptr_t x = static_cast<std::uintptr_t>(Rd64(link + static_cast<std::uintptr_t>(dir) * 8u));
        for (int steps = 0;; ++steps) {
            if (x == live) {
                return 0;
            }
            if (!SfIsEntryLink(x, snap)) {
                break;
            }
            if (x == link || steps == kMax) {
                return 0;
            }
            members[n++] = x;
            x = static_cast<std::uintptr_t>(Rd64(x + static_cast<std::uintptr_t>(dir) * 8u));
        }
        ends[dir] = x;
    }
    if (ends[0] != ends[1]) {
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        const std::uintptr_t m = members[i];
        const std::uintptr_t first = static_cast<std::uintptr_t>(Rd64(live));
        Wr64(m, first);
        Wr64(m + 8u, live);
        Wr64(first + 8u, m);
        Wr64(live, m);
    }
    return n;
}

inline int SfDestrandSnapshot(std::uintptr_t published, std::uintptr_t next) noexcept {
    constexpr int kMax = 256;
    if (!published || !next || published == next) {
        return 0;
    }
    if (!GuestReadable(published + kSfSnapshotPropagate, 16u) ||
        !GuestReadable(next + kSfSnapshotPropagate, 16u)) {
        return 0;
    }
    const std::uintptr_t head = published + kSfSnapshotPropagate;
    const std::uintptr_t live = next + kSfSnapshotPropagate;
    std::uintptr_t members[kMax];
    int n = 0;
    for (std::uintptr_t x = static_cast<std::uintptr_t>(Rd64(head)); x != head;
         x = static_cast<std::uintptr_t>(Rd64(x))) {
        if (n == kMax || !SfIsEntryLink(x, next)) {
            return 0;
        }
        members[n++] = x;
    }
    if (n == 0) {
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        const std::uintptr_t m = members[i];
        const std::uintptr_t first = static_cast<std::uintptr_t>(Rd64(live));
        Wr64(m, first);
        Wr64(m + 8u, live);
        Wr64(first + 8u, m);
        Wr64(live, m);
    }
    Wr64(head, head);
    Wr64(head + 8u, head);
    return n;
}

inline bool SfMarkNodeForUpdate(std::uintptr_t node, std::uint32_t flags) noexcept {
    if (!GuestReadable(node + kSfNodeRoot, 8u)) {
        return false;
    }
    const std::uintptr_t root = static_cast<std::uintptr_t>(Rd64(node + kSfNodeRoot));
    if (!root || !GuestReadable(root + kSfRootPending, 16u) ||
        !GuestReadable(node + kSfNodeFlags, 12u)) {
        return false;
    }
    if (Rd8(root + kSfRootInUpdate) != 0u) {
        return false;
    }
    const std::uint32_t f = Rd32(node + kSfNodeFlags);
    if ((f & kSfNodePending) == 0u) {
        Wr64(node + kSfNodeNext, Rd64(root + kSfRootPending));
        Wr64(root + kSfRootPending, node);
    }
    Wr32(node + kSfNodeFlags, f | flags | kSfNodePending);
    return true;
}

constexpr int kSfWaitingMax = 64;
std::mutex g_sf_waiting_mu;
std::uintptr_t g_sf_waiting[kSfWaitingMax]{};
std::atomic<int> g_sf_waiting_n{0};
std::atomic<std::uint64_t> g_sf_text_skipped{0};

constexpr int kSfSuspectsMax = 32;
std::mutex g_sf_suspects_mu;
std::uintptr_t g_sf_suspect_entry[kSfSuspectsMax]{};
std::uintptr_t g_sf_suspect_ctx[kSfSuspectsMax]{};
std::atomic<int> g_sf_suspects_n{0};

inline void SfWaitForLayout(std::uintptr_t node) noexcept {
    std::lock_guard<std::mutex> lk(g_sf_waiting_mu);
    int free_slot = -1;
    for (int i = 0; i < kSfWaitingMax; ++i) {
        if (g_sf_waiting[i] == node) {
            return;
        }
        if (g_sf_waiting[i] == 0 && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        free_slot = static_cast<int>(g_sf_text_skipped.load(std::memory_order_relaxed) % kSfWaitingMax);
    } else {
        g_sf_waiting_n.fetch_add(1, std::memory_order_relaxed);
    }
    g_sf_waiting[free_slot] = node;
}

inline bool SfTakeWaiting(std::uintptr_t node) noexcept {
    std::lock_guard<std::mutex> lk(g_sf_waiting_mu);
    for (int i = 0; i < kSfWaitingMax; ++i) {
        if (g_sf_waiting[i] == node) {
            g_sf_waiting[i] = 0;
            g_sf_waiting_n.fetch_sub(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

inline void SfAddSuspect(std::uintptr_t entry, std::uintptr_t ctx) noexcept {
    if (!entry || !ctx) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_sf_suspects_mu);
    int free_slot = -1;
    for (int i = 0; i < kSfSuspectsMax; ++i) {
        if (g_sf_suspect_entry[i] == entry) {
            return;
        }
        if (g_sf_suspect_entry[i] == 0 && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        return;
    }
    g_sf_suspect_entry[free_slot] = entry;
    g_sf_suspect_ctx[free_slot] = ctx;
    g_sf_suspects_n.fetch_add(1, std::memory_order_relaxed);
}

inline void SfRepairSuspects(std::uintptr_t ctx) noexcept {
    if (g_sf_suspects_n.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::uintptr_t mine[kSfSuspectsMax];
    int n = 0;
    {
        std::lock_guard<std::mutex> lk(g_sf_suspects_mu);
        for (int i = 0; i < kSfSuspectsMax; ++i) {
            if (g_sf_suspect_entry[i] && g_sf_suspect_ctx[i] == ctx) {
                mine[n++] = g_sf_suspect_entry[i];
                g_sf_suspect_entry[i] = 0;
                g_sf_suspect_ctx[i] = 0;
                g_sf_suspects_n.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }
    if (n == 0 || !GuestReadable(ctx + kSfContextActive, 8u)) {
        return;
    }
    const std::uintptr_t snap = static_cast<std::uintptr_t>(Rd64(ctx + kSfContextActive));
    for (int i = 0; i < n; ++i) {
        (void)SfRestrandEntry(mine[i], snap);
    }
}

inline std::uintptr_t SfResolveHudMovie(const void* item_ptr) noexcept {
    const std::uintptr_t item = reinterpret_cast<std::uintptr_t>(item_ptr);
    if (item < 0x10000ULL || !GuestReadable(item + kSfHudItemMovie, 8u)) {
        return 0;
    }
    const std::uintptr_t handle = static_cast<std::uintptr_t>(Rd64(item + kSfHudItemMovie));
    if (handle < 0x10000ULL || !GuestReadable(handle, 8u)) {
        return 0;
    }
    const std::uintptr_t vtbl = static_cast<std::uintptr_t>(Rd64(handle));
    if (!GuestReadable(vtbl, 8u)) {
        return 0;
    }
    const std::uintptr_t get_fn = static_cast<std::uintptr_t>(Rd64(vtbl));
    if (!InGuestText(get_fn)) {
        return 0;
    }
    std::uintptr_t movie = 0;
    reinterpret_cast<void (PS4_SYSV_ABI*)(std::uintptr_t*, std::uintptr_t)>(get_fn)(&movie, handle);
    if (movie) {
        ResolveFn<void (PS4_SYSV_ABI*)(std::uintptr_t)>(kVmaSfMovieRelease)(movie);
    }
    return movie;
}

/// Acquires a guest recursive `scePthreadMutex` with a bounded timeout (`wait_ns`),
/// returning `true` if acquired (caller must unlock) and `false` on timeout.
inline bool TryLockGuestMutexBounded(void** mtx_slot, std::uint64_t wait_ns) noexcept {
    if (!mtx_slot || *mtx_slot == nullptr) {
        return false;
    }
    auto fn_try = ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void**)>(kVmaPltSceMutexTrylock);
    if (fn_try(mtx_slot) == 0) {
        return true;
    }
    const std::uint64_t deadline = NowNs() + wait_ns;
    int iter = 0;
    while (NowNs() < deadline) {
        if (iter < 8) {
            _mm_pause();
        } else if (iter < 16) {
            std::this_thread::yield();
        } else {
            const unsigned sleep_us = (iter < 32) ? 50u : 250u;
#if defined(_WIN32)
            ::Sleep(sleep_us >= 1000u ? (sleep_us / 1000u) : 1u);
#else
            struct timespec ts {};
            ts.tv_nsec = static_cast<long>(sleep_us) * 1000L;
            ::nanosleep(&ts, nullptr);
#endif
        }
        ++iter;
        if (fn_try(mtx_slot) == 0) {
            return true;
        }
    }
    return false;
}

// Scaleform FontManager CreatedFonts HashSet exact-handle removal (0x023d6a80).
struct SfFontSetEntry {
    std::int64_t next;
    std::uint64_t natural;
    std::uint64_t handle;
    std::uint8_t byte;
    std::uint8_t pad[7];
};
static_assert(sizeof(SfFontSetEntry) == 32u);

inline bool SfFontSetRemoveHandle(std::uint8_t* table, std::uint64_t handle) noexcept {
    constexpr std::int64_t kEmpty = -2;
    constexpr std::int64_t kEnd = -1;
    constexpr std::uint64_t kMaxMask = 0xffffULL;
    if (!table || !handle) {
        return false;
    }
    std::uint64_t count = 0;
    std::uint64_t mask = 0;
    std::memcpy(&count, table, 8u);
    std::memcpy(&mask, table + 8u, 8u);
    if (count == 0u || mask > kMaxMask || ((mask + 1u) & mask) != 0u) {
        return false;
    }
    auto entry_at = [table](std::uint64_t i) noexcept -> SfFontSetEntry* {
        return reinterpret_cast<SfFontSetEntry*>(table + 16u + i * 32u);
    };
    std::uint64_t at = mask + 1u;
    for (std::uint64_t i = 0; i <= mask; ++i) {
        const SfFontSetEntry* e = entry_at(i);
        if (e->next != kEmpty && e->handle == handle) {
            at = i;
            break;
        }
    }
    if (at > mask) {
        return false;
    }
    SfFontSetEntry* e = entry_at(at);
    const std::uint64_t head = e->natural;
    if (head > mask) {
        return false;
    }
    if (head == at) {
        if (e->next == kEnd) {
            e->next = kEmpty;
        } else {
            if (e->next < 0 || static_cast<std::uint64_t>(e->next) > mask) {
                return false;
            }
            SfFontSetEntry* n = entry_at(static_cast<std::uint64_t>(e->next));
            if (n->next == kEmpty) {
                return false;
            }
            e->next = n->next;
            e->natural = n->natural;
            e->handle = n->handle;
            e->byte = n->byte;
            n->next = kEmpty;
        }
    } else {
        std::uint64_t prev = head;
        for (std::uint64_t steps = 0;; ++steps) {
            const SfFontSetEntry* p = entry_at(prev);
            if (steps > mask || p->next == kEmpty || p->next == kEnd ||
                static_cast<std::uint64_t>(p->next) > mask) {
                return false;
            }
            if (static_cast<std::uint64_t>(p->next) == at) {
                break;
            }
            prev = static_cast<std::uint64_t>(p->next);
        }
        entry_at(prev)->next = e->next;
        e->next = kEmpty;
    }
    --count;
    std::memcpy(table, &count, 8u);
    return true;
}

} // namespace

// ============================================================================
// Exported Hook Implementations
// ============================================================================

void PS4_SYSV_ABI GameEngine_FmodMemPool_Free(void* pool, void* ptr, const char* file,
                                              int line) noexcept {
    static const bool kGuardOn = EnvEnabledDefaultOn("BB_FMOD_RING_GUARD");
    using OrigFn = void (PS4_SYSV_ABI*)(void*, void*, const char*, int);
    auto orig = CachedStabilityTrampoline<kVmaFmodMemPoolFree, OrigFn>();
    if (!orig) {
        return;
    }
    const std::uintptr_t obj = reinterpret_cast<std::uintptr_t>(ptr);
    if (kGuardOn && obj >= 0x10000ULL && GuestReadable(obj, kFmodOffNode + 24u) &&
        IsFmodSoundVtable(static_cast<std::uintptr_t>(Rd64(obj))) && FmodSoundLinked(obj)) {
        const std::uintptr_t ret_addr =
            reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
        const bool keep = (ret_addr == ResolveVma(kVmaFmodSharedFreeRet)) && FmodRefusedShared(obj);
        void* crit = *GuestPtr<void*>(kVmaFmodCritPtr);
        if (crit) {
            ResolveFn<int (PS4_SYSV_ABI*)(void*)>(kVmaFmodCritEnter)(crit);
        }
        const bool unlinked = FmodSoundUnlink(obj);
        if (unlinked && keep) {
            FmodOrphanSubsound(obj);
        }
        if (crit) {
            ResolveFn<int (PS4_SYSV_ABI*)(void*)>(kVmaFmodCritLeave)(crit);
        }
        if (unlinked) {
            const std::uint64_t n =
                g_fmod_ring_unlinked.fetch_add(1, std::memory_order_relaxed) + 1;
            if (keep) {
                g_fmod_ring_orphaned.fetch_add(1, std::memory_order_relaxed);
            }
            if (n <= 16u || (n & (n - 1u)) == 0u) {
                std::printf(
                    "[FmodRing] Prevented UAF on sound 0x%llx (flags=0x%x, keep=%d, total=%llu)\n",
                    static_cast<unsigned long long>(obj), Rd32(obj + kFmodOffFlags), keep ? 1 : 0,
                    static_cast<unsigned long long>(n));
            }
            if (keep) {
                return; // Keep orphaned subsound alive so active events/releases do not UAF.
            }
        }
    }
    orig(pool, ptr, file, line);
}

std::int64_t PS4_SYSV_ABI GameEngine_GxFramePool_Borrow(std::uint8_t* ctx,
                                                        std::int64_t arg2) noexcept {
    static const bool kFixOn = EnvEnabledDefaultOn("BB_GX_FRAME_POOL_FIX");
    if (!kFixOn) {
        using OrigFn = std::int64_t (PS4_SYSV_ABI*)(std::uint8_t*, std::int64_t);
        if (auto orig = CachedStabilityTrampoline<0x01067f60ULL, OrigFn>()) {
            return orig(ctx, arg2);
        }
        return 1;
    }

    void* pool = ResolveFn<void* (PS4_SYSV_ABI*)()>(kVmaGxPoolOf)();
    if (!pool) {
        return 1;
    }
    auto* holder = *reinterpret_cast<std::uint8_t**>(ctx + 0x118u);
    if (!holder) {
        return 1;
    }
    void* target = *reinterpret_cast<void**>(holder + 0x40u);
    if (!target) {
        return 1;
    }
    ResolveFn<void (PS4_SYSV_ABI*)(void*, std::int64_t)>(kVmaGxPrepare)(holder, arg2);

    auto fn_acquire = ResolveFn<std::uint8_t* (PS4_SYSV_ABI*)(void*)>(kVmaGxAcquire);
    auto fn_yield = ResolveFn<void (PS4_SYSV_ABI*)()>(kVmaGxYield);

    std::uint8_t* entry = nullptr;
    while (!(entry = fn_acquire(pool))) {
        *reinterpret_cast<std::uint8_t**>(ctx + 0x120u) = nullptr;
        fn_yield();
    }
    *reinterpret_cast<std::uint8_t**>(ctx + 0x120u) = entry;

    auto* obj = *reinterpret_cast<std::uint8_t**>(entry + 8u);
    const std::int32_t kind = ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*)>(kVmaGxKindOf)(obj);
    if (ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*, std::int32_t, std::int32_t)>(kVmaGxCanUse)(
            target, 3, kind) != 0) {
        g_gx_pool_err_released.fetch_add(1, std::memory_order_relaxed);
        GxFramePoolGiveBack(pool, ctx, entry);
        return 1;
    }

    // 16-byte output slot matching stock `-0x40(%rbp)`..`-0x30(%rbp)`.
    std::uint64_t out[2] = {0, 0};
    if (ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void*, void*, void*, std::int32_t, std::int32_t,
                                               void*)>(kVmaGxBegin)(
            obj, obj + 0xb730u, target, 0, 3, &out[0]) != 0) {
        g_gx_pool_err_released.fetch_add(1, std::memory_order_relaxed);
        GxFramePoolGiveBack(pool, ctx, entry);
        return 1;
    }

    ResolveFn<void (PS4_SYSV_ABI*)(void*, std::uint64_t)>(kVmaGxHandOver)(
        *reinterpret_cast<void**>(ctx + 0x118u), out[0]);

    auto* obj_now = *reinterpret_cast<std::uint8_t**>(entry + 8u);
    auto* cur_holder = *reinterpret_cast<std::uint8_t**>(ctx + 0x118u);
    ResolveFn<void (PS4_SYSV_ABI*)(void*, void*, void*, std::int32_t)>(kVmaGxEnd)(
        obj_now, obj_now + 0xb730u, *reinterpret_cast<void**>(cur_holder + 0x40u), 0);
    GxFramePoolGiveBack(pool, ctx, entry);
    return 0;
}

void ScaleformNoteMovieWrapper(const void* wrapper) noexcept {
    SfNoteWrapperAddr(reinterpret_cast<std::uintptr_t>(wrapper));
}

void PS4_SYSV_ABI GameEngine_Scaleform_AdvanceJob(void* wrapper, void* arg2, std::uint32_t a3,
                                                  std::uint32_t a4) noexcept {
    SfNoteWrapperAddr(reinterpret_cast<std::uintptr_t>(wrapper));
    using OrigFn = void (PS4_SYSV_ABI*)(void*, void*, std::uint32_t, std::uint32_t);
    if (auto orig = CachedStabilityTrampoline<kVmaSfAdvanceJob, OrigFn>()) {
        orig(wrapper, arg2, a3, a4);
    }
}

void PS4_SYSV_ABI GameEngine_Scaleform_HudUpdate(void* item, void* state, float dt) noexcept {
    static const bool kMovieLockOn = EnvEnabledDefaultOn("BB_SF_MOVIE_LOCK");
    using OrigFn = void (PS4_SYSV_ABI*)(void*, void*, float);
    auto orig = CachedStabilityTrampoline<kVmaSfHudUpdate, OrigFn>();
    if (!orig) {
        return;
    }
    if (!kMovieLockOn) {
        orig(item, state, dt);
        return;
    }
    const std::uintptr_t movie = SfResolveHudMovie(item);
    SfWrapperEntry* e = movie ? SfFindMovie(movie) : nullptr;
    const std::uintptr_t w = e ? e->wrapper.load(std::memory_order_acquire) : 0;
    if (!w || !GuestReadable(w + kSfWrapperMutex, 8u) ||
        static_cast<std::uintptr_t>(Rd64(w + kSfWrapperMovie)) != movie) {
        orig(item, state, dt);
        return;
    }
    auto** mtx_slot = reinterpret_cast<void**>(w + kSfWrapperMutex);
    const bool locked = TryLockGuestMutexBounded(mtx_slot, 100000000ULL /* 100 ms */);
    orig(item, state, dt);
    if (locked) {
        ResolveFn<std::int32_t (PS4_SYSV_ABI*)(void**)>(kVmaPltSceMutexUnlock)(mtx_slot);
    }
}

void PS4_SYSV_ABI GameEngine_Scaleform_TextUpdateTransform(std::uint8_t* node, void* root_ctx,
                                                           void* data, void* transform_args,
                                                           std::uint32_t flags) noexcept {
    static const bool kTextGuardOn = EnvEnabledDefaultOn("BB_SF_TEXT_GUARD");
    using OrigFn = void (PS4_SYSV_ABI*)(std::uint8_t*, void*, void*, void*, std::uint32_t);
    auto orig = CachedStabilityTrampoline<kVmaSfTextUpdateTransform, OrigFn>();
    if (!orig) {
        return;
    }
    if (kTextGuardOn && (flags & kSfUpdateLayoutPart) != 0u && node != nullptr) {
        const std::uintptr_t node_va = reinterpret_cast<std::uintptr_t>(node);
        if (GuestReadable(node_va + kSfNodeEntry, 8u)) {
            const std::uintptr_t entry =
                static_cast<std::uintptr_t>(Rd64(node_va + kSfNodeEntry));
            const std::uintptr_t disp_data = SfEntryData(entry, kSfPageDisplay);
            if (disp_data && GuestReadable(disp_data + kSfTextLayout, 8u) &&
                Rd64(disp_data + kSfTextLayout) == 0ULL) {
                flags &= ~kSfUpdateLayoutPart;
                SfWaitForLayout(node_va);
                SfAddSuspect(entry, SfEntryContext(entry));
                const std::uint64_t n =
                    g_sf_text_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 16u || (n & (n - 1u)) == 0u) {
                    std::printf(
                        "[SfTextGuard] Deferred null-layout text transform (node=0x%llx, count=%llu)\n",
                        static_cast<unsigned long long>(node_va),
                        static_cast<unsigned long long>(n));
                }
            }
        }
    }
    orig(node, root_ctx, data, transform_args, flags);
}

void PS4_SYSV_ABI GameEngine_Scaleform_TextHandleChanges(std::uint8_t* node, void* root_ctx,
                                                         std::uint32_t change_flags) noexcept {
    static const bool kTextGuardOn = EnvEnabledDefaultOn("BB_SF_TEXT_GUARD");
    if (kTextGuardOn && (change_flags & kSfChangeTextLayout) != 0u &&
        g_sf_waiting_n.load(std::memory_order_relaxed) > 0 && node != nullptr) {
        const std::uintptr_t node_va = reinterpret_cast<std::uintptr_t>(node);
        if (GuestReadable(node_va + kSfNodeEntry, 8u)) {
            const std::uintptr_t entry =
                static_cast<std::uintptr_t>(Rd64(node_va + kSfNodeEntry));
            const std::uintptr_t disp_data = SfEntryData(entry, kSfPageDisplay);
            if (disp_data && GuestReadable(disp_data + kSfTextLayout, 8u) &&
                Rd64(disp_data + kSfTextLayout) != 0ULL && SfTakeWaiting(node_va)) {
                (void)SfMarkNodeForUpdate(node_va, kSfNodeRetransform);
            }
        }
    }
    using OrigFn = void (PS4_SYSV_ABI*)(std::uint8_t*, void*, std::uint32_t);
    if (auto orig = CachedStabilityTrampoline<kVmaSfTextHandleChanges, OrigFn>()) {
        orig(node, root_ctx, change_flags);
    }
}

std::uint8_t PS4_SYSV_ABI GameEngine_Scaleform_ContextCapture(std::uint8_t* ctx) noexcept {
    static const bool kTextGuardOn = EnvEnabledDefaultOn("BB_SF_TEXT_GUARD");
    const std::uintptr_t ctx_va = reinterpret_cast<std::uintptr_t>(ctx);
    if (kTextGuardOn && ctx_va >= 0x10000ULL) {
        SfRepairSuspects(ctx_va);
    }
    using OrigFn = std::uint8_t (PS4_SYSV_ABI*)(std::uint8_t*);
    auto orig = CachedStabilityTrampoline<kVmaSfContextCapture, OrigFn>();
    if (!orig) {
        return 0u;
    }
    const std::uint8_t ret = orig(ctx);
    if (kTextGuardOn && ret != 0u && ctx_va >= 0x10000ULL &&
        GuestReadable(ctx_va + kSfContextActive, 16u)) {
        const std::uintptr_t pub_peek =
            static_cast<std::uintptr_t>(Rd64(ctx_va + kSfContextCaptured));
        const std::uintptr_t next_peek =
            static_cast<std::uintptr_t>(Rd64(ctx_va + kSfContextActive));
        // Lock-free fast-path: 99.9% of captures have an empty propagate list (`head->next == head`).
        if (pub_peek && next_peek && pub_peek != next_peek &&
            GuestReadable(pub_peek + kSfSnapshotPropagate, 8u) &&
            static_cast<std::uintptr_t>(Rd64(pub_peek + kSfSnapshotPropagate)) !=
                pub_peek + kSfSnapshotPropagate &&
            GuestReadable(ctx_va + kSfContextLockObj, 8u)) {
            const std::uintptr_t lock_obj =
                static_cast<std::uintptr_t>(Rd64(ctx_va + kSfContextLockObj));
            if (lock_obj >= 0x10000ULL && GuestReadable(lock_obj + 0x10u, 8u)) {
                void* mtx = reinterpret_cast<void*>(lock_obj + 0x10u);
                ResolveFn<int (PS4_SYSV_ABI*)(void*)>(kVmaPltPthreadMutexLock)(mtx);
                const std::uintptr_t published =
                    static_cast<std::uintptr_t>(Rd64(ctx_va + kSfContextCaptured));
                const std::uintptr_t next =
                    static_cast<std::uintptr_t>(Rd64(ctx_va + kSfContextActive));
                (void)SfDestrandSnapshot(published, next);
                ResolveFn<int (PS4_SYSV_ABI*)(void*)>(kVmaPltPthreadMutexUnlock)(mtx);
            }
        }
    }
    return ret;
}

std::uint8_t PS4_SYSV_ABI GameEngine_Scaleform_FontSetRemoveAlt(
    std::uint8_t** set_ptr, std::uint64_t* key_handle_ptr) noexcept {
    static const bool kFontFixOn = EnvEnabledDefaultOn("BB_SF_FONT_SET_FIX");
    if (kFontFixOn && set_ptr != nullptr && key_handle_ptr != nullptr) {
        std::uint8_t* table = *set_ptr;
        const std::uint64_t handle = *key_handle_ptr;
        if (table != nullptr && handle != 0ULL && SfFontSetRemoveHandle(table, handle)) {
            return 1u;
        }
    }
    using OrigFn = std::uint8_t (PS4_SYSV_ABI*)(std::uint8_t**, std::uint64_t*);
    if (auto orig = CachedStabilityTrampoline<kVmaSfFontSetRemoveAlt, OrigFn>()) {
        return orig(set_ptr, key_handle_ptr);
    }
    return 0u;
}

} // namespace BbGameEngine

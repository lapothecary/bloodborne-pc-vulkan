// SPDX-License-Identifier: GPL-2.0-or-later
// High-FPS smooth Scaleform GFx 4 UI animation interpolator & HUD gauge FPS-invariance hooks.
//
// Hooks installed (verified byte-for-byte against Bloodborne 1.09 / CUSA03173 eboot.bin):
//   1. MovieImpl::Advance          (0x00020f00) — records live dt & manages active MovieInterpState
//   2. MovieImpl::AdvanceFrame     (0x000227c0) — captures pre-step canonical poses on nextFrame=1,
//                                                 yields immediately to C++ edits on nextFrame=0
//   3. MovieImpl::Capture callsite (0x000219ba) — applies Lerp(prev, target, alpha) before Capture
//                                                 and immediately restores canonical target after
//   4. Entry::GetWritableData      (0x00082a70) — 1-branch TLS fast path capturing canonical NodeData
//                                                 before Scaleform clones it during AdvanceFrame(1)
//   5. Entry::Destroy              (0x00082790) — purges destroyed Entry*s before Capture (UAF-proof)
//   6. MovieImpl::~MovieImpl       (0x0001dee0) — fallback cleanup when BB_GAME_ENGINE=0
//   7. HudGauge::Update            (0x01b58510) — FPS-invariant fractional accumulation for HP,
//                                                 Stamina, and Boss yellow damage-drain & heal bars
//
// Zero static TLS arrays (16 B PT_TLS total). All guest entrypoints & trampolines use PS4_SYSV_ABI.
#include "bbport_ui_interp.h"

#include "bb_env.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_settings.h"
#include "common/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace BbUiInterp {
namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

// Guest function pointer types (strict PS4 SysV ABI for Linux & Win32 MinGW CLANG64 parity).
using MovieAdvanceFn      = float (PS4_SYSV_ABI*)(void* movie, float dt, u32 catch_up, u8 capture);
using MovieAdvanceFrameFn = void (PS4_SYSV_ABI*)(void* movie, u8 next_frame, float frame_pos);
using MovieCaptureFn      = void (PS4_SYSV_ABI*)(void* movie, u8 wait);
using MovieDtorFn         = void (PS4_SYSV_ABI*)(void* movie);
using EntryDestroyFn      = void (PS4_SYSV_ABI*)(void* entry);
using GetWritableDataFn   = void* (PS4_SYSV_ABI*)(void* entry, u32 change_bits);
using TreeNodeSetMatrixFn = void (PS4_SYSV_ABI*)(void* entry, const SfMatrix2F* mat);
using HudGaugeUpdateFn    = void (PS4_SYSV_ABI*)(void* gauge, const HudGaugeInput* input, float dt);

// Verified RIP-independent prologue bytes in Bloodborne 1.09 eboot.bin.
constexpr std::array<u8, 20> kPrologueMovieAdvance = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x48, 0x81, 0xe4, 0xe0, 0xff, 0xff, 0xff};
constexpr std::array<u8, 17> kPrologueMovieAdvanceFrame = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58};
constexpr std::array<u8, 5> kCallSiteAdvanceCapture = {
    0xe8, 0xb1, 0x00, 0x00, 0x00}; // call 0x21a70 from 0x219ba
constexpr std::array<u8, 14> kPrologueGetWritableData = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x50};
constexpr std::array<u8, 17> kPrologueEntryDestroy = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
constexpr std::array<u8, 14> kPrologueMovieDtor = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x50};
constexpr std::array<u8, 20> kPrologueHudGaugeUpdate = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
    0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xb8, 0x02, 0x00, 0x00};

// Trampolines / original guest entry points.
MovieAdvanceFn      g_orig_advance           = nullptr;
MovieAdvanceFrameFn g_orig_advance_frame     = nullptr;
MovieCaptureFn      g_orig_capture           = nullptr;
MovieDtorFn         g_orig_movie_dtor        = nullptr;
EntryDestroyFn      g_orig_entry_destroy     = nullptr;
GetWritableDataFn   g_orig_get_writable_data = nullptr;
TreeNodeSetMatrixFn g_fn_set_matrix          = nullptr;
HudGaugeUpdateFn    g_orig_hud_gauge_update  = nullptr;

std::atomic<bool> g_hooks_installed{false};
std::atomic<bool> g_env_force_disabled{false};
std::atomic<bool> g_debug_log{false};

// Lightweight diagnostic counters.
std::atomic<u64> g_stat_movies_tracked{0};
std::atomic<u64> g_stat_interpolated_nodes{0};
std::atomic<u64> g_stat_skipped_teleports{0};
std::atomic<u64> g_stat_cpp_yields{0};
std::atomic<u64> g_stat_gauge_steps_fixed{0};
// Total active animated tracks across all movies (allows 0-lock fast-path exit in Entry::Destroy).
std::atomic<std::int64_t> g_active_track_count{0};

struct PreStepPose {
    SfMatrix2F mat{};
    SfCxform   cx{};
    u16        flags    = 0;
    bool       excluded = false;
};

struct NodeTrack {
    void*      entry = nullptr;
    SfMatrix2F prev_mat{};
    SfMatrix2F target_mat{};
    SfCxform   prev_cx{};
    SfCxform   target_cx{};
    bool       interp_mat = false;
    bool       interp_cx  = false;
};

struct AppliedRestore {
    void*      entry = nullptr;
    SfMatrix2F target_mat{};
    SfCxform   target_cx{};
    bool       interp_mat = false;
    bool       interp_cx  = false;
};

struct MovieInterpState {
    void* movie     = nullptr;
    void* ctx       = nullptr; // movie + 0x5350 (Scaleform::Render::ContextImpl*)
    void* tree_root = nullptr; // *(movie + 0x88) (TreeRoot Entry* — never interpolate!)
    float last_dt   = 1.0f / 30.0f;

    std::unordered_map<void*, NodeTrack>   tracks;
    std::unordered_map<void*, PreStepPose> pre_step;
    std::vector<AppliedRestore>            applied; // value-copied scratch list reused across captures

    // Entries destroyed outside MovieImpl::Advance (e.g. from C++ HUD/menu teardown).
    std::mutex         dead_mutex;
    std::vector<void*> pending_dead;

    void ClearTracks() noexcept {
        if (!tracks.empty()) {
            const auto n = static_cast<std::int64_t>(tracks.size());
            tracks.clear();
            g_active_track_count.fetch_sub(n, std::memory_order_relaxed);
        }
    }

    void EraseTrack(void* entry) noexcept {
        if (tracks.erase(entry) > 0) {
            g_active_track_count.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    void ReplaceTracks(std::unordered_map<void*, NodeTrack>&& next) noexcept {
        const auto delta =
            static_cast<std::int64_t>(next.size()) - static_cast<std::int64_t>(tracks.size());
        tracks = std::move(next);
        if (delta != 0) {
            g_active_track_count.fetch_add(delta, std::memory_order_relaxed);
        }
    }

    void DrainPendingDead() noexcept {
        std::vector<void*> local;
        {
            std::scoped_lock lk(dead_mutex);
            if (pending_dead.empty()) {
                return;
            }
            local.swap(pending_dead);
        }
        for (void* e : local) {
            EraseTrack(e);
        }
    }

    ~MovieInterpState() { ClearTracks(); }
};

std::mutex g_movies_mutex;
std::unordered_map<void*, std::shared_ptr<MovieInterpState>> g_movies;
std::unordered_map<void*, std::weak_ptr<MovieInterpState>>   g_ctx_to_movie;

// Minimal thread-local state (16 bytes of PT_TLS total).
thread_local MovieInterpState* t_active_movie       = nullptr;
thread_local bool              t_capturing_pre_step = false;

struct ScopedActiveMovie {
    MovieInterpState* prev_movie;
    bool              prev_capture;
    explicit ScopedActiveMovie(MovieInterpState* cur) noexcept
        : prev_movie(t_active_movie), prev_capture(t_capturing_pre_step) {
        t_active_movie = cur;
        t_capturing_pre_step = false;
    }
    ~ScopedActiveMovie() noexcept {
        t_active_movie = prev_movie;
        t_capturing_pre_step = prev_capture;
    }
};

struct ScopedPreStepCapture {
    bool prev;
    explicit ScopedPreStepCapture(bool enable) noexcept : prev(t_capturing_pre_step) {
        t_capturing_pre_step = enable;
    }
    ~ScopedPreStepCapture() noexcept { t_capturing_pre_step = prev; }
};

// ============================================================================
// Scaleform Internal Memory Accessors (Verified Against eboot.bin 1.09)
// ============================================================================

inline bool EntryIndex(const void* entry, std::uintptr_t& out_page, u32& out_idx) noexcept {
    if (!entry) {
        return false;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(entry);
    const std::uintptr_t page = addr & ~std::uintptr_t(0xFFFULL);
    if (addr < page + SfOffsets::kEntryPageFirstEntry) {
        return false;
    }
    const std::uintptr_t diff = addr - (page + SfOffsets::kEntryPageFirstEntry);
    if ((diff & 7u) != 0) {
        return false;
    }
    // Exact inverse of sizeof(Entry) == 0x38 = 7 * 8 (matches 0x82a9b & 0x827bc).
    const u32 idx = static_cast<u32>((diff >> 3) * 0xb6db6db7u);
    if (idx >= SfOffsets::kEntriesPerPage) {
        return false;
    }
    out_page = page;
    out_idx = idx;
    return true;
}

/// Returns ContextImpl* owning `entry` (exact mirror of 0x82780).
inline void* GetEntryContext(const void* entry) noexcept {
    if (!entry) {
        return nullptr;
    }
    const auto page = reinterpret_cast<std::uintptr_t>(entry) & ~std::uintptr_t(0xFFFULL);
    const auto* snap = *reinterpret_cast<const u8* const*>(page + SfOffsets::kEntryPageSnapshot);
    if (!snap) {
        return nullptr;
    }
    return *reinterpret_cast<void* const*>(snap + SfOffsets::kSnapshotContext);
}

/// Returns current write-snapshot NodeData* for `entry`, or nullptr if invalid or destroyed
/// (bit 0 set by Entry::Destroy at 0x8282c / 0x8285a).
inline u8* GetWriteNodeData(const void* entry) noexcept {
    std::uintptr_t page = 0;
    u32 idx = 0;
    if (!EntryIndex(entry, page, idx)) {
        return nullptr;
    }
    const auto* snap_page =
        *reinterpret_cast<const u8* const*>(page + SfOffsets::kEntryPageWriteSnapPg);
    if (!snap_page) {
        return nullptr;
    }
    const auto raw = *reinterpret_cast<const std::uintptr_t*>(
        snap_page + SfOffsets::kSnapPageDataArray + static_cast<std::size_t>(idx) * 8u);
    if (raw == 0 || (raw & 1u) != 0) {
        return nullptr;
    }
    return reinterpret_cast<u8*>(raw);
}

inline SfEntryChange* GetEntryChange(const void* entry) noexcept {
    return *reinterpret_cast<SfEntryChange* const*>(entry);
}

inline u16 ReadNodeFlags(const u8* nd) noexcept {
    u16 flags = 0;
    std::memcpy(&flags, nd + SfOffsets::kNodeDataFlags, sizeof(flags));
    return flags;
}

inline SfMatrix2F ReadNodeMatrix(const u8* nd) noexcept {
    SfMatrix2F mat{};
    std::memcpy(&mat, nd + SfOffsets::kNodeDataMatrix, sizeof(mat));
    return mat;
}

inline SfCxform ReadNodeCxform(const u8* nd) noexcept {
    SfCxform cx{};
    std::memcpy(&cx, nd + SfOffsets::kNodeDataCxform, sizeof(cx));
    return cx;
}

inline void WriteNodeCxform(u8* nd, const SfCxform& cx) noexcept {
    std::memcpy(nd + SfOffsets::kNodeDataCxform, &cx, sizeof(cx));
}

inline bool IsNodeEligible2DVisible(u16 flags) noexcept {
    return (flags & SfOffsets::kNodeFlagVisible) != 0 && (flags & SfOffsets::kNodeFlagIs3D) == 0;
}

std::atomic<u64> g_movies_gen{1};

struct TlsMovieCacheEntry {
    void* movie = nullptr;
    MovieInterpState* st = nullptr;
};
thread_local u64 t_movie_cache_gen = 0;
thread_local std::array<TlsMovieCacheEntry, 8> t_movie_cache{};
thread_local u32 t_movie_cache_next = 0;

inline MovieInterpState* GetOrCreateMovieStatePtr(void* movie) {
    const u64 gen = g_movies_gen.load(std::memory_order_acquire);
    if (t_movie_cache_gen == gen) {
        for (const auto& e : t_movie_cache) {
            if (e.movie == movie) {
                return e.st;
            }
        }
    } else {
        t_movie_cache.fill({});
        t_movie_cache_gen = gen;
    }
    void* ctx = static_cast<u8*>(movie) + SfOffsets::kMovieRenderContext;
    MovieInterpState* raw = nullptr;
    {
        std::scoped_lock lk(g_movies_mutex);
        auto it = g_movies.find(movie);
        if (it != g_movies.end()) {
            raw = it->second.get();
        } else {
            auto st = std::make_shared<MovieInterpState>();
            st->movie = movie;
            st->ctx = ctx;
            raw = st.get();
            g_movies.emplace(movie, st);
            g_ctx_to_movie[ctx] = std::move(st);
            g_stat_movies_tracked.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (raw) {
        t_movie_cache[t_movie_cache_next & 7u] = {movie, raw};
        ++t_movie_cache_next;
    }
    return raw;
}

inline std::shared_ptr<MovieInterpState> GetOrCreateMovieState(void* movie) {
    void* ctx = static_cast<u8*>(movie) + SfOffsets::kMovieRenderContext;
    std::scoped_lock lk(g_movies_mutex);
    auto it = g_movies.find(movie);
    if (it != g_movies.end()) {
        return it->second;
    }
    auto st = std::make_shared<MovieInterpState>();
    st->movie = movie;
    st->ctx = ctx;
    g_movies.emplace(movie, st);
    g_ctx_to_movie[ctx] = st;
    g_stat_movies_tracked.fetch_add(1, std::memory_order_relaxed);
    return st;
}

inline std::shared_ptr<MovieInterpState> FindMovieState(void* movie) {
    std::scoped_lock lk(g_movies_mutex);
    auto it = g_movies.find(movie);
    return (it != g_movies.end()) ? it->second : nullptr;
}

// ============================================================================
// Scaleform Hook Handlers (PS4_SYSV_ABI)
// ============================================================================

void* PS4_SYSV_ABI HookEntryGetWritableData(void* entry, u32 change_bits) noexcept {
    // 1-branch fast path: 99.99% of calls happen outside AdvanceFrame(true).
    if (!t_capturing_pre_step || !t_active_movie) {
        return g_orig_get_writable_data(entry, change_bits);
    }

    MovieInterpState* st = t_active_movie;
    if (entry && entry != st->tree_root && GetEntryContext(entry) == st->ctx) {
        constexpr u32 kExcludeBits =
            SfOffsets::kChangeVisible | SfOffsets::kChangeMatrix3D | SfOffsets::kChangeCreated;
        const SfEntryChange* chg = GetEntryChange(entry);
        const bool newly_created =
            (chg != nullptr) && ((chg->change_bits & SfOffsets::kChangeCreated) != 0);

        if (newly_created || (change_bits & kExcludeBits) != 0) {
            st->pre_step[entry].excluded = true;
        } else if ((change_bits & (SfOffsets::kChangeMatrix | SfOffsets::kChangeCxform)) != 0) {
            auto [it, inserted] = st->pre_step.emplace(entry, PreStepPose{});
            if (inserted) {
                const u8* old_nd = GetWriteNodeData(entry);
                if (!old_nd) {
                    it->second.excluded = true;
                } else {
                    const u16 flags = ReadNodeFlags(old_nd);
                    if (!IsNodeEligible2DVisible(flags)) {
                        it->second.excluded = true;
                    } else {
                        it->second.mat = ReadNodeMatrix(old_nd);
                        it->second.cx = ReadNodeCxform(old_nd);
                        it->second.flags = flags;
                        it->second.excluded = false;
                    }
                }
            }
        }
    }

    return g_orig_get_writable_data(entry, change_bits);
}

void PS4_SYSV_ABI HookEntryDestroy(void* entry) noexcept {
    if (entry) {
        if (t_active_movie && GetEntryContext(entry) == t_active_movie->ctx) {
            if (t_capturing_pre_step) {
                t_active_movie->pre_step[entry].excluded = true;
            }
            t_active_movie->EraseTrack(entry);
        } else if (g_active_track_count.load(std::memory_order_relaxed) > 0) {
            if (void* ctx = GetEntryContext(entry)) {
                std::shared_ptr<MovieInterpState> target;
                {
                    std::scoped_lock lk(g_movies_mutex);
                    auto it = g_ctx_to_movie.find(ctx);
                    if (it != g_ctx_to_movie.end()) {
                        target = it->second.lock();
                    }
                }
                if (target) {
                    std::scoped_lock dlk(target->dead_mutex);
                    target->pending_dead.push_back(entry);
                }
            }
        }
    }
    g_orig_entry_destroy(entry);
}

void PS4_SYSV_ABI HookMovieAdvanceFrame(void* movie, u8 next_frame, float frame_pos) noexcept {
    MovieInterpState* st = t_active_movie;
    if (!st || st->movie != movie) {
        g_orig_advance_frame(movie, next_frame, frame_pos);
        return;
    }

    st->DrainPendingDead();
    st->tree_root = *reinterpret_cast<void* const*>(static_cast<const u8*>(movie) +
                                                    SfOffsets::kMovieTreeRoot);

    if (!Enabled()) {
        st->ClearTracks();
        g_orig_advance_frame(movie, next_frame, frame_pos);
        return;
    }

    if (next_frame == 0) {
        // Sub-frame (5 of 6 frames @ 170 FPS): run original, then immediately yield any tracked
        // node that C++ mutated outside the SWF timeline -> 0.0 ms input/cursor latency.
        g_orig_advance_frame(movie, next_frame, frame_pos);
        st->DrainPendingDead();
        if (!st->tracks.empty()) {
            for (auto it = st->tracks.begin(); it != st->tracks.end();) {
                const NodeTrack& tr = it->second;
                const u8* nd = GetWriteNodeData(tr.entry);
                bool drop = (nd == nullptr);
                if (!drop) {
                    const u16 flags = ReadNodeFlags(nd);
                    if (!IsNodeEligible2DVisible(flags)) {
                        drop = true;
                    } else if (tr.interp_mat && !Matrix2FEqual(ReadNodeMatrix(nd), tr.target_mat)) {
                        drop = true;
                    } else if (tr.interp_cx && !CxformEqual(ReadNodeCxform(nd), tr.target_cx)) {
                        drop = true;
                    }
                }
                if (drop) {
                    it = st->tracks.erase(it);
                    g_active_track_count.fetch_sub(1, std::memory_order_relaxed);
                    g_stat_cpp_yields.fetch_add(1, std::memory_order_relaxed);
                } else {
                    ++it;
                }
            }
        }
        return;
    }

    // 30 Hz SWF timeline step: capture pre-step canonical NodeData via GetWritableData hook.
    st->pre_step.clear();
    {
        ScopedPreStepCapture cap(true);
        g_orig_advance_frame(movie, next_frame, frame_pos);
    }
    st->DrainPendingDead();

    std::unordered_map<void*, NodeTrack> next_tracks;
    if (!st->pre_step.empty()) {
        next_tracks.reserve(st->pre_step.size());
        for (const auto& [entry, pre] : st->pre_step) {
            if (pre.excluded || !entry || entry == st->tree_root) {
                continue;
            }
            const SfEntryChange* chg = GetEntryChange(entry);
            if (chg && (chg->change_bits &
                        (SfOffsets::kChangeCreated | SfOffsets::kChangeVisible |
                         SfOffsets::kChangeMatrix3D)) != 0) {
                continue;
            }
            const u8* cur_nd = GetWriteNodeData(entry);
            if (!cur_nd) {
                continue;
            }
            const u16 cur_flags = ReadNodeFlags(cur_nd);
            if (!IsNodeEligible2DVisible(cur_flags)) {
                continue;
            }
            const SfMatrix2F cur_mat = ReadNodeMatrix(cur_nd);
            const SfCxform   cur_cx  = ReadNodeCxform(cur_nd);

            NodeTrack tr{};
            tr.entry = entry;

            if (!Matrix2FEqual(pre.mat, cur_mat)) {
                if (IsSmoothMatrixStep(pre.mat, cur_mat)) {
                    tr.prev_mat = pre.mat;
                    tr.target_mat = cur_mat;
                    tr.interp_mat = true;
                } else {
                    g_stat_skipped_teleports.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (!CxformEqual(pre.cx, cur_cx)) {
                if (IsSmoothCxformStep(pre.cx, cur_cx)) {
                    tr.prev_cx = pre.cx;
                    tr.target_cx = cur_cx;
                    tr.interp_cx = true;
                } else {
                    g_stat_skipped_teleports.fetch_add(1, std::memory_order_relaxed);
                }
            }

            if (tr.interp_mat || tr.interp_cx) {
                next_tracks.emplace(entry, tr);
            }
        }
    }
    st->pre_step.clear();
    st->ReplaceTracks(std::move(next_tracks));
}

void PS4_SYSV_ABI HookMovieCapture(void* movie, u8 wait) noexcept {
    MovieInterpState* st = t_active_movie;
    if (!st || st->movie != movie) {
        g_orig_capture(movie, wait);
        return;
    }

    st->DrainPendingDead();
    if (st->tracks.empty()) {
        g_orig_capture(movie, wait);
        return;
    }

    const auto* mbytes = static_cast<const u8*>(movie);
    float time_rem = 0.0f;
    float frame_time = 0.0f;
    std::memcpy(&time_rem, mbytes + SfOffsets::kMovieTimeRemainder, sizeof(float));
    std::memcpy(&frame_time, mbytes + SfOffsets::kMovieFrameTime, sizeof(float));

    if (!Enabled() || !ShouldInterpolateFrame(st->last_dt, frame_time)) {
        // Low-FPS (<= ~35 FPS), dt==0, or toggle disabled: clear tracks and capture already-canonical pose.
        st->ClearTracks();
        g_orig_capture(movie, wait);
        return;
    }

    const float alpha = ComputeSubframeAlpha(time_rem, frame_time);
    st->applied.clear();
    st->applied.reserve(st->tracks.size());

    // 1. Pre-Capture Apply: write smooth interpolated pose into Render::TreeNode.
    for (auto it = st->tracks.begin(); it != st->tracks.end();) {
        NodeTrack& tr = it->second;
        const u8* nd = GetWriteNodeData(tr.entry);
        bool drop = (nd == nullptr);
        if (!drop) {
            const u16 flags = ReadNodeFlags(nd);
            if (!IsNodeEligible2DVisible(flags)) {
                drop = true;
            } else if (tr.interp_mat && !Matrix2FEqual(ReadNodeMatrix(nd), tr.target_mat)) {
                drop = true;
            } else if (tr.interp_cx && !CxformEqual(ReadNodeCxform(nd), tr.target_cx)) {
                drop = true;
            }
        }
        if (drop) {
            it = st->tracks.erase(it);
            g_active_track_count.fetch_sub(1, std::memory_order_relaxed);
            g_stat_cpp_yields.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        if (tr.interp_mat) {
            const SfMatrix2F m = LerpMatrix2F(tr.prev_mat, tr.target_mat, alpha);
            g_fn_set_matrix(tr.entry, &m);
        }
        if (tr.interp_cx) {
            const SfCxform c = LerpCxform(tr.prev_cx, tr.target_cx, alpha);
            if (auto* wnd = static_cast<u8*>(
                    g_orig_get_writable_data(tr.entry, SfOffsets::kChangeCxform))) {
                WriteNodeCxform(wnd, c);
            }
        }
        st->applied.push_back(
            AppliedRestore{tr.entry, tr.target_mat, tr.target_cx, tr.interp_mat, tr.interp_cx});
        ++it;
    }

    // 2. Capture interpolated snapshot for GXRenderThread.
    g_orig_capture(movie, wait);

    // 3. Post-Capture Canonical Restore: immediately put exact PS4 canonical target back into the
    //    new pCurrentSnapshot so C++ / AS3 / next AdvanceFrame(true) never see interpolated data,
    //    and Context::HasChanges() stays true on the next sub-frame until animation finishes.
    for (const AppliedRestore& r : st->applied) {
        if (st->tracks.find(r.entry) == st->tracks.end() || !GetWriteNodeData(r.entry)) {
            continue;
        }
        if (r.interp_mat) {
            g_fn_set_matrix(r.entry, &r.target_mat);
        }
        if (r.interp_cx) {
            if (auto* wnd = static_cast<u8*>(
                    g_orig_get_writable_data(r.entry, SfOffsets::kChangeCxform))) {
                WriteNodeCxform(wnd, r.target_cx);
            }
        }
    }

    if (!st->applied.empty()) {
        g_stat_interpolated_nodes.fetch_add(st->applied.size(), std::memory_order_relaxed);
    }
    st->applied.clear();
}

float PS4_SYSV_ABI HookMovieAdvance(void* movie, float dt, u32 frame_catch_up, u8 capture) noexcept {
    if (!movie) {
        return g_orig_advance(movie, dt, frame_catch_up, capture);
    }
    if (!Enabled() && g_active_track_count.load(std::memory_order_relaxed) == 0) {
        return g_orig_advance(movie, dt, frame_catch_up, capture);
    }

    MovieInterpState* st = GetOrCreateMovieStatePtr(movie);
    st->DrainPendingDead();
    if (dt > 0.0f && std::isfinite(dt)) {
        st->last_dt = dt;
    } else if (dt <= 0.0f) {
        // Explicit dt == 0 setup/flush call: keep canonical without overwriting valid last_dt.
        st->ClearTracks();
    }

    ScopedActiveMovie guard(st);
    return g_orig_advance(movie, dt, frame_catch_up, capture);
}

void PS4_SYSV_ABI HookMovieDtor(void* movie) noexcept {
    OnMovieDestroyed(movie);
    g_orig_movie_dtor(movie);
}

// ============================================================================
// HUD HP / Stamina / Boss Gauge FPS-Invariance Hook (0x01b58510)
// ============================================================================

std::mutex g_gauge_mutex;
std::unordered_map<void*, HudGaugeFracAccum> g_gauge_accum;

void PS4_SYSV_ABI HookHudGaugeUpdate(void* gauge, const HudGaugeInput* input, float dt) noexcept {
    if (!gauge || !input) {
        g_orig_hud_gauge_update(gauge, input, dt);
        return;
    }

    auto* g = static_cast<u8*>(gauge);
    s32 last_max = -1;
    std::memcpy(&last_max, g + HudGaugeOffsets::kLastRenderedMax, sizeof(s32));

    // Uninitialized gauge (< 0), disabled toggle, invalid/negative values, or <= ~33.3 FPS:
    // clear any stale fractional remainder and run stock PS4 code verbatim.
    if (!Enabled() || last_max < 0 || !std::isfinite(dt) || dt <= 0.0f ||
        dt >= (1.0f / 30.0f) * 0.90f || input->cur_val < 0 || input->max_val <= 0) {
        if (last_max < 0 || !Enabled()) {
            std::scoped_lock lk(g_gauge_mutex);
            g_gauge_accum.erase(gauge);
        }
        g_orig_hud_gauge_update(gauge, input, dt);
        return;
    }

    HudGaugeState st{};
    std::memcpy(&st.prev_input_val, g + HudGaugeOffsets::kPrevInputVal, sizeof(s32));
    std::memcpy(&st.anim_cur_val, g + HudGaugeOffsets::kAnimCurVal, sizeof(s32));
    std::memcpy(&st.yellow_val, g + HudGaugeOffsets::kYellowVal, sizeof(s32));
    std::memcpy(&st.hold_timer, g + HudGaugeOffsets::kHoldTimer, sizeof(float));
    std::memcpy(&st.prev_max_val, g + HudGaugeOffsets::kPrevMaxVal, sizeof(s32));

    HudGaugeFracAccum frac{};
    {
        std::scoped_lock lk(g_gauge_mutex);
        auto it = g_gauge_accum.find(gauge);
        if (it != g_gauge_accum.end()) {
            frac = it->second;
        }
    }

    const HudGaugeStepResult res = StepHudGaugeFpsInvariant(st, frac, *input, dt);

    {
        std::scoped_lock lk(g_gauge_mutex);
        if (frac.rem_heal == 0.0f && frac.rem_yellow == 0.0f) {
            g_gauge_accum.erase(gauge);
        } else {
            // Cap map size defensively in case many transient enemy gauges appear over a long session.
            if (g_gauge_accum.size() > 256) {
                g_gauge_accum.clear();
            }
            g_gauge_accum[gauge] = frac;
        }
    }

    // Guard negative computed values (never expected when cur_val >= 0, fallback cleanly if so).
    if (res.out_anim_val < 0 || res.out_yellow_val < 0) {
        g_orig_hud_gauge_update(gauge, input, dt);
        return;
    }

    // Write updated FPS-invariant state back into the guest HudGaugeObj.
    std::memcpy(g + HudGaugeOffsets::kPrevMaxVal, &st.prev_max_val, sizeof(s32));
    std::memcpy(g + HudGaugeOffsets::kHoldTimer, &st.hold_timer, sizeof(float));
    std::memcpy(g + HudGaugeOffsets::kYellowVal, &st.yellow_val, sizeof(s32));

    // Pass proxy input with cur_val = anim_val and rally_override = yellow_val (>= 0) so original
    // 0x1b58510 skips its per-frame max/5 & max/45 integer steps and executes 100% of Half 2
    // (0x1b586eb..0x1b58e37) to update Scaleform MovieClips identically to PS4.
    HudGaugeInput proxy = *input;
    proxy.cur_val = res.out_anim_val;
    proxy.rally_override = res.out_yellow_val;
    std::memcpy(g + HudGaugeOffsets::kPrevInputVal, &res.out_anim_val, sizeof(s32));
    std::memcpy(g + HudGaugeOffsets::kAnimCurVal, &res.out_anim_val, sizeof(s32));

    g_orig_hud_gauge_update(gauge, &proxy, dt);

    // Restore canonical prev_input_val (input->cur_val) and anim_cur_val so subsequent frames track
    // real changes accurately.
    std::memcpy(g + HudGaugeOffsets::kPrevInputVal, &st.prev_input_val, sizeof(s32));
    std::memcpy(g + HudGaugeOffsets::kAnimCurVal, &st.anim_cur_val, sizeof(s32));
    g_stat_gauge_steps_fixed.fetch_add(1, std::memory_order_relaxed);
}

// ============================================================================
// Executable Stub Allocator & Detour Installer (Linux & Win32 POSIX mmap)
// ============================================================================

u8* MapStubPageNear(const u8* image, std::size_t alloc_bytes) {
    const long gran = std::max<long>(::sysconf(_SC_PAGESIZE), 65536L);
    const auto base = reinterpret_cast<std::int64_t>(image);
    constexpr std::int64_t kReach = 0x7000'0000ll;
    for (std::int64_t step = 1; step * (32ll << 20) < kReach; ++step) {
        for (const std::int64_t sign : {-1ll, 1ll}) {
            const std::int64_t at = (base + sign * step * (32ll << 20)) & ~std::int64_t(gran - 1);
            if (at <= 0) {
                continue;
            }
            void* p = ::mmap(reinterpret_cast<void*>(at), alloc_bytes,
                             PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) {
                return static_cast<u8*>(p);
            }
        }
    }
    return nullptr;
}

bool WriteVerifiedBytes(u8* addr, const u8* bytes, std::size_t len, std::size_t page) {
    const auto begin = reinterpret_cast<std::uintptr_t>(addr) & ~(page - 1u);
    const auto end = (reinterpret_cast<std::uintptr_t>(addr) + len + page - 1u) & ~(page - 1u);
    if (::mprotect(reinterpret_cast<void*>(begin), end - begin,
                   PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    if (len > 1) {
        std::memcpy(addr + 1, bytes + 1, len - 1);
    }
    __atomic_store_n(addr, bytes[0], __ATOMIC_SEQ_CST);
    ::mprotect(reinterpret_cast<void*>(begin), end - begin, Core::GuestCodeProtection());
    return true;
}

struct StubArena {
    u8*         base = nullptr;
    std::size_t used = 0;
    std::size_t cap  = 0;

    u8* EmitAbsJmp(const void* target) noexcept {
        constexpr std::size_t kLen = 14;
        if (used + kLen > cap) {
            return nullptr;
        }
        u8* p = base + used;
        used += 16; // 16-byte aligned entries
        p[0] = 0xff;
        p[1] = 0x25;
        std::memset(p + 2, 0, 4);
        const auto addr = reinterpret_cast<u64>(target);
        std::memcpy(p + 6, &addr, sizeof(addr));
        return p;
    }

    u8* EmitOriginalTrampoline(const u8* prologue, std::size_t len, const u8* resume_addr) noexcept {
        const std::size_t total = len + 14;
        const std::size_t aligned = (total + 15u) & ~std::size_t(15u);
        if (used + aligned > cap) {
            return nullptr;
        }
        u8* p = base + used;
        used += aligned;
        std::memcpy(p, prologue, len);
        p[len + 0] = 0xff;
        p[len + 1] = 0x25;
        std::memset(p + len + 2, 0, 4);
        const auto addr = reinterpret_cast<u64>(resume_addr);
        std::memcpy(p + len + 6, &addr, sizeof(addr));
        return p;
    }
};

template <std::size_t N, typename FnPtr>
bool InstallFunctionDetour(u8* image, u64 image_size, u64 vma, const std::array<u8, N>& expected,
                           const void* host_fn, FnPtr& out_orig, StubArena& arena,
                           std::size_t page, const char* name) {
    static_assert(N >= 5, "Detour prologue must be at least 5 bytes for rel32 jmp");
    if (vma + N > image_size) {
        std::fprintf(stderr, "[bb_vulkan] UI Interp: %s out of image bounds\n", name);
        return false;
    }
    u8* site = image + vma;
    if (std::memcmp(site, expected.data(), N) != 0) {
        std::fprintf(stderr, "[bb_vulkan] UI Interp: %s prologue mismatch at 0x%llx\n",
                     name, static_cast<unsigned long long>(vma));
        return false;
    }
    u8* jmp_stub = arena.EmitAbsJmp(host_fn);
    u8* orig_tramp = arena.EmitOriginalTrampoline(expected.data(), N, site + N);
    if (!jmp_stub || !orig_tramp) {
        return false;
    }
    const std::int64_t rel = jmp_stub - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        std::fprintf(stderr, "[bb_vulkan] UI Interp: %s stub out of rel32 range\n", name);
        return false;
    }
    out_orig = reinterpret_cast<FnPtr>(orig_tramp);
    std::array<u8, N> patch{};
    patch.fill(0x90);
    patch[0] = 0xe9;
    const auto rel32 = static_cast<s32>(rel);
    std::memcpy(patch.data() + 1, &rel32, sizeof(rel32));
    if (!WriteVerifiedBytes(site, patch.data(), N, page)) {
        out_orig = nullptr;
        return false;
    }
    return true;
}

bool InstallCallSiteHook(u8* image, u64 image_size, u64 vma, const std::array<u8, 5>& expected,
                         const void* host_fn, StubArena& arena, std::size_t page,
                         const char* name) {
    if (vma + 5 > image_size) {
        return false;
    }
    u8* site = image + vma;
    if (std::memcmp(site, expected.data(), 5) != 0) {
        std::fprintf(stderr, "[bb_vulkan] UI Interp: %s callsite mismatch at 0x%llx\n",
                     name, static_cast<unsigned long long>(vma));
        return false;
    }
    u8* jmp_stub = arena.EmitAbsJmp(host_fn);
    if (!jmp_stub) {
        return false;
    }
    const std::int64_t rel = jmp_stub - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    std::array<u8, 5> patch{};
    patch[0] = 0xe8;
    const auto rel32 = static_cast<s32>(rel);
    std::memcpy(patch.data() + 1, &rel32, sizeof(rel32));
    return WriteVerifiedBytes(site, patch.data(), 5, page);
}

void DumpStatsAtExit() {
    if (!g_debug_log.load(std::memory_order_relaxed)) {
        return;
    }
    const Stats s = GetStats();
    std::printf(
        "[bb_vulkan] UI Interp summary: movies=%llu interp_nodes=%llu skipped_teleports=%llu "
        "cpp_yields=%llu gauge_steps=%llu\n",
        static_cast<unsigned long long>(s.movies_tracked),
        static_cast<unsigned long long>(s.interpolated_nodes),
        static_cast<unsigned long long>(s.skipped_teleports),
        static_cast<unsigned long long>(s.cpp_yields),
        static_cast<unsigned long long>(s.gauge_steps_fixed));
}

} // namespace

bool Enabled() noexcept {
    if (g_env_force_disabled.load(std::memory_order_relaxed)) {
        return false;
    }
    return BbSettings::Get().ui_interp.load(std::memory_order_relaxed);
}

void OnMovieDestroyed(void* movie) noexcept {
    if (!movie) {
        return;
    }
    std::shared_ptr<MovieInterpState> removed;
    {
        std::scoped_lock lk(g_movies_mutex);
        auto it = g_movies.find(movie);
        if (it == g_movies.end()) {
            return;
        }
        removed = std::move(it->second);
        g_movies.erase(it);
        if (removed && removed->ctx) {
            g_ctx_to_movie.erase(removed->ctx);
        }
        g_movies_gen.fetch_add(1, std::memory_order_release);
    }
    if (removed) {
        removed->ClearTracks();
    }
}

Stats GetStats() noexcept {
    Stats s{};
    s.movies_tracked = g_stat_movies_tracked.load(std::memory_order_relaxed);
    s.interpolated_nodes = g_stat_interpolated_nodes.load(std::memory_order_relaxed);
    s.skipped_teleports = g_stat_skipped_teleports.load(std::memory_order_relaxed);
    s.cpp_yields = g_stat_cpp_yields.load(std::memory_order_relaxed);
    s.gauge_steps_fixed = g_stat_gauge_steps_fixed.load(std::memory_order_relaxed);
    return s;
}

void PatchImage(unsigned char* image, std::uint64_t size) {
    if (!image || size < 0x02000000ULL) {
        return;
    }
    if (const char* dbg = bb_env("BB_UI_INTERP_DEBUG"); dbg && dbg[0] == '1') {
        g_debug_log.store(true, std::memory_order_relaxed);
        std::atexit(&DumpStatsAtExit);
    }
    // Note: BB_UI_INTERP=0 completely skips installing hooks (zero-overhead killswitch).
    if (const char* env = bb_env("BB_UI_INTERP"); env && env[0] == '0' && env[1] == '\0') {
        g_env_force_disabled.store(true, std::memory_order_relaxed);
        std::printf("[bb_vulkan] Smooth UI Interpolation: disabled at boot (BB_UI_INTERP=0)\n");
        return;
    }

    const auto page = static_cast<std::size_t>(std::max<long>(::sysconf(_SC_PAGESIZE), 4096L));
    constexpr std::size_t kArenaSize = 4096;
    u8* stub_mem = MapStubPageNear(image, kArenaSize);
    if (!stub_mem) {
        std::fprintf(stderr, "[bb_vulkan] UI Interp: failed to map executable stub page\n");
        return;
    }
    StubArena arena{stub_mem, 0, kArenaSize};

    g_fn_set_matrix = reinterpret_cast<TreeNodeSetMatrixFn>(image + Vma::kTreeNodeSetMatrix);
    g_orig_capture = reinterpret_cast<MovieCaptureFn>(image + Vma::kMovieImplCapture);

    // Pre-verify all 6 Scaleform sites atomically before writing any bytes so a non-1.09 binary
    // never ends up with a half-installed hook chain.
    auto check_site = [&](u64 vma, const auto& expected, const char* name) -> bool {
        if (vma + expected.size() > size ||
            std::memcmp(image + vma, expected.data(), expected.size()) != 0) {
            std::fprintf(stderr, "[bb_vulkan] UI Interp: %s byte check failed at 0x%llx\n",
                         name, static_cast<unsigned long long>(vma));
            return false;
        }
        return true;
    };

    bool ok_sf =
        check_site(Vma::kEntryGetWritableData, kPrologueGetWritableData, "Entry::GetWritableData") &&
        check_site(Vma::kEntryDestroy, kPrologueEntryDestroy, "Entry::Destroy") &&
        check_site(Vma::kMovieImplDtor, kPrologueMovieDtor, "MovieImpl::~MovieImpl") &&
        check_site(Vma::kMovieImplAdvanceFrm, kPrologueMovieAdvanceFrame, "MovieImpl::AdvanceFrame") &&
        check_site(Vma::kAdvanceCallCapture, kCallSiteAdvanceCapture, "MovieImpl::Advance->Capture") &&
        check_site(Vma::kMovieImplAdvance, kPrologueMovieAdvance, "MovieImpl::Advance");

    if (ok_sf) {
        ok_sf &= InstallFunctionDetour(image, size, Vma::kEntryGetWritableData, kPrologueGetWritableData,
                                       reinterpret_cast<const void*>(&HookEntryGetWritableData),
                                       g_orig_get_writable_data, arena, page, "Entry::GetWritableData");
        ok_sf &= InstallFunctionDetour(image, size, Vma::kEntryDestroy, kPrologueEntryDestroy,
                                       reinterpret_cast<const void*>(&HookEntryDestroy),
                                       g_orig_entry_destroy, arena, page, "Entry::Destroy");
        ok_sf &= InstallFunctionDetour(image, size, Vma::kMovieImplDtor, kPrologueMovieDtor,
                                       reinterpret_cast<const void*>(&HookMovieDtor),
                                       g_orig_movie_dtor, arena, page, "MovieImpl::~MovieImpl");
        ok_sf &= InstallFunctionDetour(image, size, Vma::kMovieImplAdvanceFrm,
                                       kPrologueMovieAdvanceFrame,
                                       reinterpret_cast<const void*>(&HookMovieAdvanceFrame),
                                       g_orig_advance_frame, arena, page, "MovieImpl::AdvanceFrame");
        ok_sf &= InstallCallSiteHook(image, size, Vma::kAdvanceCallCapture, kCallSiteAdvanceCapture,
                                     reinterpret_cast<const void*>(&HookMovieCapture),
                                     arena, page, "MovieImpl::Advance->Capture");
        ok_sf &= InstallFunctionDetour(image, size, Vma::kMovieImplAdvance, kPrologueMovieAdvance,
                                       reinterpret_cast<const void*>(&HookMovieAdvance),
                                       g_orig_advance, arena, page, "MovieImpl::Advance");
    }

    const bool ok_gauge = InstallFunctionDetour(
        image, size, Vma::kHudGaugeUpdate, kPrologueHudGaugeUpdate,
        reinterpret_cast<const void*>(&HookHudGaugeUpdate),
        g_orig_hud_gauge_update, arena, page, "HudGauge::Update");

    // Lock stub page to RX now that all trampolines are finalized.
    ::mprotect(stub_mem, kArenaSize, PROT_READ | PROT_EXEC);

    g_hooks_installed.store(ok_sf || ok_gauge, std::memory_order_release);
    std::printf(
        "[bb_vulkan] Smooth UI Interpolation: Scaleform GFx=%s, HUD HP/Stamina Gauge=%s (toggle=%s)\n",
        ok_sf ? "ACTIVE" : "FAILED", ok_gauge ? "ACTIVE" : "FAILED",
        Enabled() ? "ON" : "OFF");
}

} // namespace BbUiInterp

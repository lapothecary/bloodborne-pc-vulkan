// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: small read-only guest buffers (constants) copied by the GPU command thread (stage A of
// the draw pipeline, vk_draw_pipe.h) into this ring, so the draw recording thread only binds
// them. Positions are monotonic byte counts; a region is reused once the submission that
// recorded its last draw has completed on the GPU. Stage B stamps each packet it records with
// the submission tick (Stamp), stage A retires stamps whose tick the GPU has passed.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <optional>

#include "common/assert.h"
#include "common/types.h"
#include "buffers/buffer.h"
#include "render/scheduler.h"

namespace Vulkan {

class ConstantRing {
public:
    struct Layout {
        u64 capacity;
        u64 capacity_mask;
        u64 memo_guard_bytes;
        u64 effective_capacity;
    };

    /// Single Meyers-singleton layout: eliminates cross-TU `.ctors` COMDAT static initialization
    /// order hazards on Windows MinGW/CLANG64 where interdependent `static inline const` globals
    /// can initialize in reverse link order (leaving `CapacityMask = ~0ULL` or `EffectiveCapacity = 0`).
    /// 32 MiB power-of-2; BB_CONSTANT_RING_MB (diagnostics) rounded up to power-of-2 so
    /// `Allocate()` uses 1-cycle `& capacity_mask` instead of 3x 64-bit hardware `divq` per CB.
    /// Keeping `effective_capacity = capacity - memo_guard_bytes` mathematically guarantees no
    /// physical byte can be overwritten while any later tick that memo-reused it is still in
    /// flight on the FIFO graphics queue.
    [[nodiscard]] static const Layout& GetLayout() noexcept {
        static const Layout layout = [] {
            const char* env = std::getenv("BB_CONSTANT_RING_MB");
            const u64 mb = env ? std::strtoull(env, nullptr, 10) : 0;
            const u64 raw = (mb ? mb : 32ull) << 20;
            const u64 cap = std::bit_ceil(raw);
            const u64 guard = std::min<u64>(4ull << 20, cap / 4ull);
            return Layout{cap, cap - 1ull, guard, cap - guard};
        }();
        return layout;
    }

    [[nodiscard]] static u64 GetCapacity() noexcept {
        return GetLayout().capacity;
    }
    [[nodiscard]] static u64 GetCapacityMask() noexcept {
        return GetLayout().capacity_mask;
    }
    [[nodiscard]] static u64 GetMemoGuardBytes() noexcept {
        return GetLayout().memo_guard_bytes;
    }
    [[nodiscard]] static u64 GetEffectiveCapacity() noexcept {
        return GetLayout().effective_capacity;
    }

    ConstantRing(const Instance& instance, Scheduler& scheduler_)
        : scheduler{scheduler_},
          capacity{GetLayout().capacity},
          capacity_mask{GetLayout().capacity_mask},
          effective_capacity{GetLayout().effective_capacity},
          buffer{instance, 0, capacity, VideoCore::MemoryType::Stream, "bbport constant ring"} {
        ASSERT(!buffer.mapped_data.empty());
        ASSERT(capacity >= (1ull << 20) && (capacity & capacity_mask) == 0ull);
        ASSERT(effective_capacity > 0ull && effective_capacity < capacity);
    }

    [[nodiscard]] vk::Buffer Handle() const noexcept {
        return buffer.Handle();
    }

    /// Stage A / Resolve consumer: `size` bytes at `alignment`; returns the ring offset, or
    /// nullopt when the ring is still in use by the GPU (the caller leaves the binding to stage B).
    [[gnu::always_inline]] std::optional<u64> Allocate(u64 size, u64 alignment) noexcept {
        if (size > effective_capacity) [[unlikely]] {
            return std::nullopt;
        }
        // Proactively drain `stamps` strictly on the consumer thread every 32 allocations so
        // tiny high-FPS menu submissions never overflow the stamp queue without bouncing the
        // producer's `stamps_head` cache line on every CB allocation.
        if ((retire_probe++ & 31u) == 0u) [[unlikely]] {
            if (stamps_head.load(std::memory_order_relaxed) -
                    stamps_tail.load(std::memory_order_relaxed) >=
                (kStampsCap / 2u)) [[unlikely]] {
                Retire();
            }
        }
        u64 at = (position + alignment - 1ull) & ~(alignment - 1ull);
        u64 off = at & capacity_mask;
        if (off + size > capacity) [[unlikely]] {
            at += capacity - off; // wrap to the ring start
            off = 0ull;
        }
        if (at + size > effective_capacity && (at + size - effective_capacity) > retired)
            [[unlikely]] {
            Retire();
            if (at + size > effective_capacity && (at + size - effective_capacity) > retired) {
                return std::nullopt;
            }
        }
        position = at + size;
        return off;
    }

    /// Stage A / Resolve consumer: checks whether `size` bytes at `alignment` fit without advancing
    /// `position`.
    [[nodiscard]] bool HasFreeSpace(u64 size, u64 alignment = 256) noexcept {
        if (size > effective_capacity) [[unlikely]] {
            return false;
        }
        u64 at = (position + alignment - 1ull) & ~(alignment - 1ull);
        const u64 off = at & capacity_mask;
        if (off + size > capacity) [[unlikely]] {
            at += capacity - off;
        }
        if (at + size > effective_capacity && (at + size - effective_capacity) > retired)
            [[unlikely]] {
            Retire();
            if (at + size > effective_capacity && (at + size - effective_capacity) > retired) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] u8* Data(u64 offset) noexcept {
        return buffer.mapped_data.data() + offset;
    }

    /// Stage A, after writing: makes the bytes visible to the GPU.
    void Flush(u64 offset, u64 size) {
        if (!buffer.is_coherent) {
            buffer.Flush(offset, size);
        }
    }

    /// Stage A / Resolve consumer: the position the next packet's allocations end at.
    [[nodiscard]] u64 Position() const noexcept {
        return position;
    }

    /// Stage A / Resolve consumer: highest monotonic byte position retired by the GPU.
    [[nodiscard]] u64 Retired() const noexcept {
        return retired;
    }

    /// Stage B producer, after recording a packet whose allocations end at `end`. Stamps of one
    /// submission tick are merged: only the last end per tick is published. Always flushes any
    /// older tick's pending end even when `end == pending_end` so a full ring can never starve.
    /// Strictly SPSC producer-only: NEVER mutates `retired` or `stamps_tail`.
    void Stamp(u64 end) {
        const u64 tick = scheduler.CurrentTick();
        if (tick != pending_tick && pending_end != last_published) {
            Publish(pending_end, pending_tick);
        }
        if (end > pending_end) {
            pending_end = end;
            pending_tick = tick;
        }
    }

    /// Stage B producer: publish any pending end once `scheduler.CurrentTick()` has advanced past
    /// `pending_tick`, even when subsequent packets did not allocate from this ring.
    void FlushIfTickAdvanced() noexcept {
        if (pending_end == last_published) [[likely]] {
            return;
        }
        const u64 tick = scheduler.CurrentTick();
        if (tick != pending_tick) {
            Publish(pending_end, pending_tick);
        }
    }

private:
    static constexpr size_t kStampsCap = 2048u;
    static constexpr size_t kStampsMask = kStampsCap - 1u;

    void UpdateLatest(u64 end, u64 tick) noexcept {
        const u64 seq = latest_seq.load(std::memory_order_relaxed);
        latest_seq.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        latest_end.store(end, std::memory_order_relaxed);
        latest_tick.store(tick, std::memory_order_relaxed);
        latest_seq.store(seq + 2, std::memory_order_release);
    }

    bool ReadLatest(u64& out_end, u64& out_tick) const noexcept {
        for (int attempt = 0; attempt < 4; ++attempt) {
            const u64 s1 = latest_seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u || s1 == 0u) {
                return false;
            }
            const u64 e = latest_end.load(std::memory_order_relaxed);
            const u64 t = latest_tick.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            const u64 s2 = latest_seq.load(std::memory_order_relaxed);
            if (s1 == s2) {
                out_end = e;
                out_tick = t;
                return true;
            }
        }
        return false;
    }

    void Publish(u64 end, u64 tick) noexcept {
        last_published = end;
        UpdateLatest(end, tick);
        const u64 at = stamps_head.load(std::memory_order_relaxed);
        if (at - stamps_tail.load(std::memory_order_acquire) >= kStampsCap) {
            return; // full: latest_{end,tick} guarantees full retirement once tick finishes
        }
        stamps[at & kStampsMask] = {end, tick};
        stamps_head.store(at + 1, std::memory_order_release);
    }

    /// Consumer-only: retires completed GPU submission ticks and advances `retired`.
    void Retire() {
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        u64 at = stamps_tail.load(std::memory_order_relaxed);
        const u64 head = stamps_head.load(std::memory_order_acquire);
        while (at < head && semaphore->IsFree(stamps[at & kStampsMask].tick)) {
            const u64 stamp_end = stamps[at & kStampsMask].end;
            if (stamp_end > retired) {
                retired = stamp_end;
            }
            ++at;
        }
        stamps_tail.store(at, std::memory_order_release);
        if (at == head) {
            u64 l_end = 0;
            u64 l_tick = 0;
            if (ReadLatest(l_end, l_tick) && l_end > retired && semaphore->IsFree(l_tick)) {
                retired = l_end;
            }
        }
    }

    struct StampEntry {
        u64 end;
        u64 tick;
    };
    Scheduler& scheduler;
    const u64 capacity;
    const u64 capacity_mask;
    const u64 effective_capacity;
    VideoCore::Buffer buffer;
    u64 position = 0;     ///< consumer thread only
    u64 retired = 0;      ///< consumer thread only: the GPU is done with everything before this
    u32 retire_probe = 0; ///< consumer thread only: periodic proactive stamp drain counter
    alignas(64) u64 pending_end = 0; ///< producer thread only (separate cache line from consumer)
    u64 pending_tick = 0, last_published = 0;
    std::array<StampEntry, kStampsCap> stamps{};
    alignas(64) std::atomic<u64> stamps_head{0}; ///< producer writes, consumer reads
    alignas(64) std::atomic<u64> stamps_tail{0}; ///< consumer writes, producer reads
    alignas(64) std::atomic<u64> latest_seq{0};  ///< producer writes (seqlock for overflow recovery)
    std::atomic<u64> latest_end{0};
    std::atomic<u64> latest_tick{0};
};

} // namespace Vulkan

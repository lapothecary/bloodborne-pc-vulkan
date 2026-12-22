// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: two-stage draw pipeline (docs/parallel_gpu.md, "Two-stage draw pipeline").
//
// The GPU command thread (stage A) decodes PM4, keeps the register file and selects pipelines;
// for a direct draw it writes a packet (the register blocks changed since the previous packet,
// the stages' user data, the draw parameters) into this ring and goes on decoding. The draw
// recording thread (stage B) owns the caches, the barriers and the command recording while
// packets are in flight: it applies each packet to its own copy of the registers and runs the
// rest of the draw. Anything else stage A does on that state waits for stage B to run dry
// (Drain) and then runs on stage A as before.

#pragma once

#include <cstdlib>
#include "bbport_threads.h"
#include "bbport_sections.h"
#include "bbport_timeline.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <cstdio>
#include <thread>
#include <vector>
#include <x86intrin.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#endif

#include "common/assert.h"
#include "common/atomic_wait.h"
#include "common/thread.h"
#include "common/types.h"

namespace Vulkan {

class DrawPipe {
public:
    /// Runs a packet on stage B.
    using Handler = void (*)(void* context, const u8* packet, u32 size);

    DrawPipe(Handler handler_, void* context_) : handler{handler_}, context{context_} {
        ring = std::make_unique<u8[]>(Capacity);
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }

    ~DrawPipe() {
        Drain();
        for (auto& worker : resolvers) {
            worker.request_stop();
        }
        resolve_wake.fetch_add(1, std::memory_order_seq_cst);
        Common::AtomicNotifyAll(resolve_wake);
        resolvers.clear(); // joined before the ring goes
        thread.request_stop();
        published.fetch_add(0, std::memory_order_seq_cst);
        wake.fetch_add(1, std::memory_order_seq_cst);
        Common::AtomicNotifyOne(wake);
    }

    /// True on the draw recording thread.
    [[nodiscard]] static bool OnStageB() noexcept {
        return on_stage_b;
    }

    [[nodiscard]] u32 StageBThreadId() const noexcept {
        return stage_b_tid.load(std::memory_order_acquire);
    }

    /// Stage A: space for a packet of `size` bytes (8-byte aligned), valid until Commit().
    u8* Begin(u32 size) {
        size = Align(size + sizeof(Header));
        ASSERT(size <= Capacity / 4);
        u64 at = head;
        const u64 offset = at % Capacity;
        if (offset + size > Capacity) {
            // Wrap: the rest of the ring is skipped (a header with zero size marks it).
            WaitForSpace(at, Capacity - offset);
            reinterpret_cast<Header*>(ring.get() + offset)->size = 0;
            at += Capacity - offset;
            head = at;
            published.store(at, std::memory_order_release);
        }
        WaitForSpace(at, size);
        pending_size = size;
        auto* header = reinterpret_cast<Header*>(ring.get() + at % Capacity);
        header->size = size;
        // Write-intent prefetch for the upcoming packet slot in the ring to hide L2/L3 RFO misses.
        __builtin_prefetch(ring.get() + ((at + size) % Capacity), 1, 1);
        return reinterpret_cast<u8*>(header + 1);
    }

    /// Stage A: hands the packet from Begin() to stage B. `resolve`: a resolve worker completes
    /// it first (StartResolvers; without workers the flag is ignored).
    void Commit(u32 payload_size, bool resolve = false) {
        reinterpret_cast<Header*>(ring.get() + head % Capacity)->payload = payload_size;
        const bool has_resolvers = (num_resolvers != 0);
        if (has_resolvers) {
            const u64 pkt_num = packets + 1;
            auto& slot = slots[pkt_num & SlotMask];
            slot.at = head;
            slot.state.store(resolve ? SlotPending : SlotDone, std::memory_order_release);
            if (resolve) {
                const u64 q_idx = resolve_enqueued++;
                resolve_queue[q_idx & SlotMask] = pkt_num;
                resolve_published.store(resolve_enqueued, std::memory_order_release);
                BbSections::resolve_packets.store(resolve_enqueued, std::memory_order_relaxed);
            }
        }
        head += pending_size;
        published.store(head, std::memory_order_release);
        ++packets;
        BbSections::pipe_packets.store(packets, std::memory_order_relaxed);
        // Single StoreLoad barrier pairing with sleeping/resolvers_sleeping seq_cst stores instead
        // of 4 separate `memory_order_seq_cst` XCHG instructions per draw packet.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (has_resolvers && resolve && resolvers_sleeping.load(std::memory_order_relaxed)) [[unlikely]] {
            resolve_wake.fetch_add(1, std::memory_order_release);
            BbSections::resolve_wakes.fetch_add(1, std::memory_order_relaxed);
            if (num_resolvers == 1) {
                Common::AtomicNotifyOne(resolve_wake);
            } else {
                Common::AtomicNotifyAll(resolve_wake);
            }
        }
        if (sleeping.load(std::memory_order_relaxed)) [[unlikely]] {
            wake.fetch_add(1, std::memory_order_release);
            Common::AtomicNotifyOne(wake);
        }
    }

    void WakeResolversIfSleeping() noexcept {
        if (num_resolvers != 0 && resolvers_sleeping.load(std::memory_order_acquire)) [[unlikely]] {
            resolve_wake.fetch_add(1, std::memory_order_release);
            BbSections::resolve_wakes.fetch_add(1, std::memory_order_relaxed);
            Common::AtomicNotifyAll(resolve_wake);
        }
    }

    /// Stage 2 (docs/pipeline_4stage.ru.md): `count` threads complete the packets committed with
    /// `resolve` in packet order of claim (each worker sees its own packets in increasing order),
    /// before stage B runs them. Called once, before any packet.
    using Resolver = void (*)(void* context, u8* packet, u32 size, u64 number, u32 worker);
    void StartResolvers(Resolver resolver_, u32 count) {
        resolver = resolver_;
        num_resolvers = count;
        slots = std::make_unique<Slot[]>(SlotMask + 1);
        resolve_queue = std::make_unique<u64[]>(SlotMask + 1);
        for (u32 i = 0; i < count; ++i) {
            resolvers.emplace_back([this, i](std::stop_token stop) { ResolverRun(stop, i); });
        }
    }
    [[nodiscard]] u32 ResolverCount() const noexcept {
        return static_cast<u32>(resolvers.size());
    }
    /// Stage A: waits until every packet up to `number` is resolved.
    void WaitResolved(u64 number) {
        if (resolvers.empty()) {
            return;
        }
        number = std::min(number, packets);
        if (resolved_prefix < number) {
            WakeResolversIfSleeping();
        }
        while (resolved_prefix < number) {
            if (slots[(resolved_prefix + 1) & SlotMask].state.load(std::memory_order_acquire) ==
                SlotDone) {
                ++resolved_prefix;
            } else {
                WakeResolversIfSleeping();
                ++resolve_waits;
                __builtin_ia32_pause();
            }
        }
    }
    u64 resolve_waits = 0; ///< statistics (stage A): spins waiting for resolve workers

    /// Why stage A drained (statistics): a PM4 opcode, or one of these.
    enum Reason : u32 {
        ReasonConstRam = 256,
        ReasonCommands,
        ReasonCompute,
        ReasonSubmissionEnd,
        ReasonDraw,
        ReasonRasterizer,
        NumReasons,
    };
    std::array<u64, NumReasons> drains_by_reason{};
    std::array<u64, NumReasons> cycles_by_reason{};

    /// Stage A: waits until stage B has run every committed packet.
    void Drain(u32 reason = ReasonRasterizer) {
        if (consumed.load(std::memory_order_acquire) == head) {
            return;
        }
        WakeResolversIfSleeping();
        ++drains;
        const u32 slot = reason < NumReasons ? reason : ReasonRasterizer;
        ++drains_by_reason[slot];
        const bool measure = BbSections::Enabled();
        const u64 start = measure ? __rdtsc() : 0ULL;
        static const u32 max_pauses = BbThreads::Available() <= 8u ? 256u : 4096u;
        for (u32 spins = 0; consumed.load(std::memory_order_acquire) != head; ++spins) {
            if (spins < max_pauses) {
                __builtin_ia32_pause();
            } else if (spins < max_pauses + 64u) {
                std::this_thread::yield();
            } else {
                Common::AccurateSleep(std::chrono::microseconds(50), nullptr, false);
            }
        }
        if (measure) {
            const u64 waited = __rdtsc() - start;
            drain_cycles += waited;
            cycles_by_reason[slot] += waited;
            BbSections::pipe_drains.store(drains, std::memory_order_relaxed);
            BbSections::pipe_drain_cycles.store(drain_cycles, std::memory_order_relaxed);
            BbSections::ExcludeFromADecode(waited);
        }
    }

    /// Stage A: the number the next committed packet gets (packets are numbered from 1), and
    /// whether stage B has run the packet with that number.
    [[nodiscard]] u64 NextPacket() const noexcept {
        return packets + 1;
    }
    [[nodiscard]] bool ReachedPacket(u64 number) const noexcept {
        return consumed_packets.load(std::memory_order_acquire) >= number;
    }
    [[nodiscard]] u64 ConsumedPackets() const noexcept {
        return consumed_packets.load(std::memory_order_acquire);
    }
    /// Stage B: the number of the packet it runs.
    [[nodiscard]] u64 RunningPacket() const noexcept {
        return consumed_packets.load(std::memory_order_relaxed) + 1;
    }
    /// Stage A: waits until stage B has run the packet `number` (Drain: all of them).
    void WaitForPacket(u64 number, u32 reason) {
        if (ReachedPacket(number)) {
            return;
        }
        WakeResolversIfSleeping();
        ++drains;
        const u32 slot = reason < NumReasons ? reason : ReasonRasterizer;
        ++drains_by_reason[slot];
        const bool measure = BbSections::Enabled();
        const u64 start = measure ? __rdtsc() : 0ULL;
        static const u32 max_pauses = BbThreads::Available() <= 8u ? 256u : 4096u;
        for (u32 spins = 0; !ReachedPacket(number); ++spins) {
            if (spins < max_pauses) {
                __builtin_ia32_pause();
            } else if (spins < max_pauses + 64u) {
                std::this_thread::yield();
            } else {
                Common::AccurateSleep(std::chrono::microseconds(50), nullptr, false);
            }
        }
        if (measure) {
            const u64 waited = __rdtsc() - start;
            drain_cycles += waited;
            cycles_by_reason[slot] += waited;
            BbSections::pipe_drains.store(drains, std::memory_order_relaxed);
            BbSections::pipe_drain_cycles.store(drain_cycles, std::memory_order_relaxed);
            BbSections::ExcludeFromADecode(waited);
        }
    }

    /// Stage A: position after the last committed packet; Reached(position) once B ran it.
    [[nodiscard]] u64 Head() const noexcept {
        return head;
    }
    [[nodiscard]] bool Reached(u64 position) const noexcept {
        return consumed.load(std::memory_order_acquire) >= position;
    }

    [[nodiscard]] bool Idle() const noexcept {
        return consumed.load(std::memory_order_acquire) == head;
    }
    /// Stage B: the position of the packet it runs (packets before it have run).
    [[nodiscard]] u64 Consumed() const noexcept {
        return consumed.load(std::memory_order_acquire);
    }
    /// Stage B: bytes of packets committed and not run yet (the work queued for this thread).
    [[nodiscard]] u64 Backlog() const noexcept {
        return published.load(std::memory_order_acquire) - consumed.load(std::memory_order_relaxed);
    }
    /// Stage B (inside `handler`): returns the next already-published packet's payload if ready,
    /// or nullptr if no packet is queued after the currently running one.
    [[nodiscard]] const u8* PeekNext(u32& out_payload_size) const noexcept {
        const u64 avail = published.load(std::memory_order_acquire);
        u64 next_at = stage_b_next_at;
        if (next_at >= avail) {
            return nullptr;
        }
        const auto* hdr = reinterpret_cast<const Header*>(ring.get() + next_at % Capacity);
        if (hdr->size == 0) {
            next_at += Capacity - next_at % Capacity;
            if (next_at >= avail) {
                return nullptr;
            }
            hdr = reinterpret_cast<const Header*>(ring.get() + next_at % Capacity);
            if (hdr->size == 0) {
                return nullptr;
            }
        }
        out_payload_size = hdr->payload;
        return reinterpret_cast<const u8*>(hdr + 1);
    }

    /// Statistics: Stage A counters isolated on their own 64-byte cache line from Stage B's
    /// `busy_cycles` to eliminate per-draw cross-core MESI RFO false sharing.
    alignas(64) u64 packets = 0, drains = 0, drain_cycles = 0;
    alignas(64) std::atomic<u64> busy_cycles{0};

private:
    struct Header {
        u32 size;    ///< bytes to the next packet (0: wrap to the ring start)
        u32 payload; ///< bytes written by the producer
    };
    static constexpr u64 Capacity = 16ull << 20;

    static constexpr u32 Align(u32 size) {
        return (size + 63) & ~63u;
    }

    void WaitForSpace(u64 at, u64 size) {
        static const u32 max_pauses = BbThreads::Available() <= 8u ? 256u : 2048u;
        for (u32 spins = 0; at + size - consumed.load(std::memory_order_acquire) > Capacity;
             ++spins) {
            if (spins < max_pauses) {
                __builtin_ia32_pause();
            } else if (spins < max_pauses + 64u) {
                std::this_thread::yield();
            } else {
                Common::AccurateSleep(std::chrono::microseconds(50), nullptr, false);
            }
        }
    }

    enum class LineWaitMode : u8 { Pause = 0, Mwaitx = 1, Umwait = 2 };

    static LineWaitMode DetectLineWaitMode() noexcept {
        static const LineWaitMode mode = [] {
            const char* env = std::getenv("BB_PIPE_MWAIT");
            if (env && env[0] == '0') {
                return LineWaitMode::Pause;
            }
#if defined(__x86_64__) || defined(_M_X64)
            unsigned a = 0, b = 0, c = 0, d = 0;
            if (__get_cpuid(0x80000001u, &a, &b, &c, &d) && (c & (1u << 29))) {
                return LineWaitMode::Mwaitx;
            }
            if (__get_cpuid_count(7u, 0u, &a, &b, &c, &d) && (c & (1u << 5))) {
                return LineWaitMode::Umwait;
            }
#endif
            return LineWaitMode::Pause;
        }();
        return mode;
    }

#if defined(__x86_64__) || defined(_M_X64)
    [[gnu::noinline, gnu::target("mwaitx")]] static void MonitorWaitMwaitx(
        const std::atomic<u64>& word, u64 seen, u32 tsc_timeout) noexcept {
        _mm_monitorx(const_cast<std::atomic<u64>*>(&word), 0, 0);
        if (word.load(std::memory_order_acquire) != seen) {
            return;
        }
        _mm_mwaitx(0x2u, 0u, tsc_timeout); // ECX bit 1 = timer in EBX, EAX 0 = C1
    }

    [[gnu::noinline, gnu::target("waitpkg")]] static void MonitorWaitUmwait(
        const std::atomic<u64>& word, u64 seen, u32 tsc_timeout) noexcept {
        _umonitor(const_cast<std::atomic<u64>*>(&word));
        if (word.load(std::memory_order_acquire) != seen) {
            return;
        }
        _umwait(1u, __rdtsc() + tsc_timeout); // C0.1 fast-wake state
    }
#endif

    static void MonitorLineSlice(const std::atomic<u64>& word, u64 seen, u32 tsc_slice) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
        const LineWaitMode mode = DetectLineWaitMode();
        if (mode == LineWaitMode::Mwaitx) {
            MonitorWaitMwaitx(word, seen, tsc_slice);
            return;
        }
        if (mode == LineWaitMode::Umwait) {
            MonitorWaitUmwait(word, seen, tsc_slice);
            return;
        }
#endif
        (void)word;
        (void)seen;
        (void)tsc_slice;
        __builtin_ia32_pause();
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("bb:DrawRec");
        BbThreads::PinToDrawRecCore();
        on_stage_b = true;
        BbSections::recording_thread = true;
        stage_b_tid.store(static_cast<u32>(gettid()), std::memory_order_release);
        const bool hw_mwait = DetectLineWaitMode() != LineWaitMode::Pause;
        u64 at = 0;
        while (true) {
            // Packets follow each other within microseconds while a frame is decoded: spin
            // (using hardware MWAITX/UMWAIT on AMD Zen / Intel 12th+ gen to idle core power and
            // yield SMT resources with instant store wakeup), and sleep only after a longer pause.
            u64 available = published.load(std::memory_order_acquire);
            if (available == at) {
                BbTimeline::Note(BbTimeline::RecorderIdleBegin);
                // With few hardware threads (Steam Deck: 8) a long spin takes time from the
                // game's own threads; on >= 16 threads Stage B has an isolated physical core
                // inside CCD1, so 150 us keeps it awake across intra-frame pass transitions
                // while sleeping cleanly during the 2+ ms inter-frame wait. BB_PIPE_SPIN_US overrides.
                static const auto spin_time = std::chrono::microseconds([] {
                    if (const char* env = std::getenv("BB_PIPE_SPIN_US")) {
                        return std::max(0, std::atoi(env));
                    }
                    const u32 cpus = BbThreads::Available();
                    if (cpus <= 8u) {
                        return 4;
                    }
                    return cpus >= 16 ? 150 : (cpus >= 12 ? 35 : 15);
                }());
                const auto spin_until = std::chrono::steady_clock::now() + spin_time;
                for (u32 spins = 1; available == at; ++spins) {
                    if (stop.stop_requested()) {
                        return;
                    }
                    if (hw_mwait) {
                        MonitorLineSlice(published, at, 12000u);
                    } else {
                        __builtin_ia32_pause();
                    }
                    const bool check_deadline = hw_mwait ? ((spins & 3u) == 0u) : !(spins & 255u);
                    if (check_deadline && std::chrono::steady_clock::now() >= spin_until) {
                        const u32 seen = wake.load(std::memory_order_seq_cst);
                        sleeping.store(true, std::memory_order_seq_cst);
                        if (published.load(std::memory_order_seq_cst) == at &&
                            !stop.stop_requested()) {
                            Common::AtomicWait(wake, seen, std::memory_order_seq_cst);
                        }
                        sleeping.store(false, std::memory_order_relaxed);
                    }
                    available = published.load(std::memory_order_acquire);
                }
                BbTimeline::Note(BbTimeline::RecorderIdleEnd);
            }
            const auto* header = reinterpret_cast<const Header*>(ring.get() + at % Capacity);
            if (header->size == 0) {
                at += Capacity - at % Capacity;
                consumed.store(at, std::memory_order_release);
                continue;
            }
            if (!resolvers.empty()) {
                // Its resolve worker may still be completing it.
                const auto& slot = slots[(consumed_packets.load(std::memory_order_relaxed) + 1) &
                                         SlotMask];
                if (slot.state.load(std::memory_order_acquire) != SlotDone) {
                    const u64 w0 = BbSections::Enabled() ? __rdtsc() : 0;
                    WakeResolversIfSleeping();
                    for (u32 spins = 0; slot.state.load(std::memory_order_acquire) != SlotDone;
                         ++spins) {
                        // Wake often while the resolver is expected within microseconds, then
                        // rarely: a preempted resolver still counts as sleeping, and a wake per
                        // 64 spins became a 150k/s syscall storm during a starvation stall.
                        if ((spins < 4096u) ? ((spins & 63u) == 0u) : ((spins & 1023u) == 0u)) {
                            WakeResolversIfSleeping();
                        }
                        if (spins < 4096u) {
                            __builtin_ia32_pause();
                        } else if (spins < 16384u) {
                            std::this_thread::yield();
                        } else {
                            // Long wait (well over 1 ms; normal is < 0.1 ms): really block for
                            // 100 us so the resolve worker gets this core (on Windows yield only
                            // hands the CPU to threads queued on the same processor).
                            Common::AccurateSleep(std::chrono::microseconds(100), nullptr, false);
                        }
                    }
                    if (w0) {
                        const u64 wprev =
                            BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
                        BbSections::stage_b_wait_res_cycles.store(wprev + (__rdtsc() - w0),
                                                                  std::memory_order_relaxed);
                    }
                }
            }
            stage_b_next_at = at + header->size;
            if (stage_b_next_at < available) {
                const u8* next_pkt = ring.get() + (stage_b_next_at % Capacity);
                __builtin_prefetch(next_pkt, 0, 1);
                __builtin_prefetch(next_pkt + 64, 0, 1);
            }
            const bool measure = BbSections::Enabled();
            const u64 start = measure ? __rdtsc() : 0ULL;
            handler(context, reinterpret_cast<const u8*>(header + 1), header->payload);
            if (measure) {
                const u64 delta = __rdtsc() - start;
                const u64 total_busy = busy_cycles.load(std::memory_order_relaxed) + delta;
                busy_cycles.store(total_busy, std::memory_order_relaxed);
                BbSections::pipe_busy_cycles.store(total_busy, std::memory_order_relaxed);
            }
            at += header->size;
            // Single-writer release store (eliminates ~300k/s lock xaddq RMWs on Stage B).
            const u64 next_consumed = consumed_packets.load(std::memory_order_relaxed) + 1ULL;
            consumed_packets.store(next_consumed, std::memory_order_release);
            consumed.store(at, std::memory_order_release);
        }
    }

    void ResolverRun(std::stop_token stop, u32 worker) {
        char name[16];
        std::snprintf(name, sizeof(name), "bb:Resolve%u", worker);
        Common::SetCurrentThreadName(name);
        BbThreads::PinToGpuDomain();
        static const int spin_us = [] {
            if (const char* env = std::getenv("BB_RESOLVE_SPIN_US")) {
                return std::max(0, std::atoi(env));
            }
            // Live A/B telemetry: 0 us + O(1) resolve_queue drops bb:Resolve0 from 2.44 ms/f
            // (100 us) / 1.94 ms/f (10 us) down to 1.55 ms/f with lower Stage A time too.
            return 0;
        }();
        static const auto spin_time = std::chrono::microseconds(spin_us);
        const bool hw_mwait = DetectLineWaitMode() != LineWaitMode::Pause;
        const bool single_worker = (num_resolvers == 1);
        u64 single_q = 0;
        while (!stop.stop_requested()) {
            u64 q_idx = single_worker ? single_q : resolve_claim.load(std::memory_order_relaxed);
            u64 pub = resolve_published.load(std::memory_order_acquire);
            if (q_idx >= pub) {
                const auto spin_until =
                    spin_us > 0 ? (std::chrono::steady_clock::now() + spin_time)
                                : std::chrono::steady_clock::time_point{};
                for (u32 spins = 1; q_idx >= pub; ++spins) {
                    if (stop.stop_requested()) {
                        return;
                    }
                    if (hw_mwait) {
                        MonitorLineSlice(resolve_published, pub, 12000u);
                    } else {
                        __builtin_ia32_pause();
                    }
                    // Adaptive pause / monitored wait (~14-20 us) avoids futex wait/wake syscalls
                    // between consecutive draws while still sleeping cleanly between frames.
                    const bool should_sleep =
                        spin_us == 0
                            ? (hw_mwait ? ((spins & 3u) == 0u) : ((spins & 1023u) == 0u))
                            : ((hw_mwait || !(spins & 63u)) &&
                               std::chrono::steady_clock::now() >= spin_until);
                    if (should_sleep) {
                        const u32 seen = resolve_wake.load(std::memory_order_seq_cst);
                        resolvers_sleeping.fetch_add(1, std::memory_order_seq_cst);
                        if (q_idx >= resolve_published.load(std::memory_order_seq_cst) &&
                            !stop.stop_requested()) {
                            Common::AtomicWait(resolve_wake, seen, std::memory_order_seq_cst);
                        }
                        resolvers_sleeping.fetch_sub(1, std::memory_order_relaxed);
                    }
                    if (!single_worker) {
                        q_idx = resolve_claim.load(std::memory_order_relaxed);
                    }
                    pub = resolve_published.load(std::memory_order_acquire);
                }
                continue;
            }
            if (single_worker) {
                ++single_q;
            } else if (!resolve_claim.compare_exchange_weak(q_idx, q_idx + 1,
                                                            std::memory_order_acq_rel)) {
                continue;
            }
            const u64 number = resolve_queue[q_idx & SlotMask];
            auto& slot = slots[number & SlotMask];
            if (slot.state.load(std::memory_order_acquire) == SlotPending) {
                auto* header = reinterpret_cast<Header*>(ring.get() + slot.at % Capacity);
                const u64 t0 = BbSections::Enabled() ? __rdtsc() : 0;
                resolver(context, reinterpret_cast<u8*>(header + 1), header->payload, number,
                         worker);
                if (t0) {
                    const u64 dt = __rdtsc() - t0;
                    if (single_worker) {
                        const u64 prev =
                            BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
                        BbSections::resolve_busy_cycles.store(prev + dt, std::memory_order_relaxed);
                    } else {
                        BbSections::resolve_busy_cycles.fetch_add(dt, std::memory_order_relaxed);
                    }
                }
                slot.state.store(SlotDone, std::memory_order_release);
            }
        }
    }

    // Packet slots of the resolve stage: as many as packets fit in the ring (64-byte minimum).
    static constexpr u64 SlotMask = (Capacity / 64) - 1;
    enum : u32 { SlotPending = 1, SlotDone = 2 };
    struct Slot {
        u64 at = 0; ///< the packet's header position
        std::atomic<u32> state{0};
    };
    std::unique_ptr<Slot[]> slots;
    std::unique_ptr<u64[]> resolve_queue;
    Resolver resolver = nullptr;
    u32 num_resolvers = 0;
    u64 resolved_prefix = 0; ///< stage A
    u64 resolve_enqueued = 0; ///< stage A
    alignas(64) std::atomic<u64> resolve_published{0};
    alignas(64) std::atomic<u64> resolve_claim{0};
    alignas(64) std::atomic<u32> resolve_wake{0};
    std::atomic<u32> resolvers_sleeping{0};
    std::vector<std::jthread> resolvers;

    static inline thread_local bool on_stage_b = false;
    Handler handler;
    void* context;
    std::unique_ptr<u8[]> ring;
    u64 head = 0; ///< stage A's write position
    u32 pending_size = 0;
    u64 stage_b_next_at = 0; ///< stage B's next packet offset while running current packet
    alignas(64) std::atomic<u64> published{0};
    alignas(64) std::atomic<u64> consumed{0};
    std::atomic<u64> consumed_packets{0}; ///< packets stage B has run (NextPacket numbers)
    alignas(64) std::atomic<u32> wake{0};
    std::atomic<bool> sleeping{false};
    std::atomic<u32> stage_b_tid{0};
    std::jthread thread;
};

} // namespace Vulkan

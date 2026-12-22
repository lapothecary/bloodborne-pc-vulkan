// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the command stream of a queue. Commands are recorded in order, by default on
// recording threads (closures handed over in chunks, segments recorded in parallel into their
// own command buffers); render passes open and close as the state asks; submissions signal a
// timeline semaphore whose ticks free deferred operations. Guest memory copies and the fences
// after them run in order with the commands (RecordOrdered).
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <span>
#include <thread>
#include <vector>

#include "bbport_copy.h"
#include "bbport_toggles.h"
#include "common/assert.h"
#include "common/atomic_wait.h"
#include "common/unique_function.h"
#include "render/dynamic_state.h"
#include "render/gfx_push_state_tracker.h"
#include "render/present_pacing.h"
#include "render/record_chunk.h"
#include "render/vk_breadcrumbs.h"
#include "vulkan/command_pool.h"
#include "vulkan/timeline.h"

namespace Vulkan {

class Instance;

/// An attachment of a render pass: its view and layout, and whether (and to what) it is
/// cleared when the pass begins.
struct RenderAttachment {
    vk::ImageView image_view;
    vk::ImageLayout image_layout;
    std::array<u32, 4> clear_value; ///< color bits; depth: [0] float bits, [1] stencil
    union {
        u32 is_clear; ///< color: cleared
        struct {
            bool has_depth;
            bool depth_clear;
            bool has_stencil;
            bool stencil_clear;
        };
    };
};
static_assert(std::has_unique_object_representations_v<RenderAttachment>);

/// A render pass: compared bytewise to tell whether an open one can go on.
struct RenderState {
    std::array<RenderAttachment, 8> color_attachments;
    RenderAttachment depth_stencil_attachment;
    u16 width;
    u16 height;
    u16 num_layers;
    u8 num_color_attachments;
    /// 0: inline primary pass; non-zero: secondary command buffer pass without primary occlusion
    /// queries (guest BeginQuery..EndQuery pairs stay inside a single inline command list).
    u8 secondary_contents;

    bool operator==(const RenderState& other) const noexcept {
        return std::memcmp(this, &other, sizeof(RenderState)) == 0;
    }
};
static_assert(std::has_unique_object_representations_v<RenderState>);

/// What a submission waits for and signals besides the scheduler's own timeline tick.
struct SubmitInfo {
    static constexpr u32 MaxSemaphores = 4;
    std::array<vk::Semaphore, MaxSemaphores> wait_semas{};
    std::array<u64, MaxSemaphores> wait_ticks{};
    std::array<vk::PipelineStageFlags, MaxSemaphores> wait_stages{
        vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands,
        vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands};
    std::array<vk::Semaphore, MaxSemaphores> signal_semas{};
    std::array<u64, MaxSemaphores> signal_ticks{};
    vk::Fence fence{};
    u64 present_id = 0; ///< VK_NV_low_latency2 submission presentID (0 = unassociated)
    bool mark_render_submit = false; ///< Emit RENDERSUBMIT_START/END around the real vkQueueSubmit
    u32 num_wait_semas = 0;
    u32 num_signal_semas = 0;
    /// Queue operations that go out right before the submission, in queue order (sparse
    /// binds): with BB_ASYNC_SUBMIT the submission itself goes out later, on a recording thread.
    std::vector<std::function<void()>> before_submit;
    /// Queue operations that go out immediately AFTER the graphics vkQueueSubmit succeeds, on the
    /// same submitting thread (used by AsyncComputeQueue to submit dependent compute work right
    /// after its graphics timeline signal enters the driver).
    std::vector<std::function<void()>> after_submit;

    /// `tick` of a timeline semaphore (1 for a binary one). Merges duplicate timeline semaphores
    /// to max(tick) and union(stage) so multiple async-compute waits never overflow MaxSemaphores.
    void AddWait(vk::Semaphore semaphore, u64 tick = 1,
                 vk::PipelineStageFlags stage = vk::PipelineStageFlagBits::eAllCommands) {
        for (u32 i = 0; i < num_wait_semas; ++i) {
            if (wait_semas[i] == semaphore) {
                wait_ticks[i] = std::max(wait_ticks[i], tick);
                wait_stages[i] |= stage;
                return;
            }
        }
        ASSERT(num_wait_semas < MaxSemaphores);
        wait_semas[num_wait_semas] = semaphore;
        wait_ticks[num_wait_semas] = tick;
        wait_stages[num_wait_semas++] = stage;
    }
    void AddSignal(vk::Semaphore semaphore, u64 tick = 1) {
        ASSERT(num_signal_semas < MaxSemaphores);
        signal_semas[num_signal_semas] = semaphore;
        signal_ticks[num_signal_semas++] = tick;
    }
    void AddSignal(vk::Fence fence_) {
        fence = fence_;
    }
};

using SubmitFunc = Common::UniqueFunction<void, SubmitInfo&>;

class Scheduler {
public:
    /// `threaded_recording`: commands passed to Record() are recorded by recording threads.
    /// `use_present_queue`: submits to `instance.GetPresentQueue()` when a dedicated graphics
    /// present queue is available (bypassing `Scheduler::submit_mutex`).
    explicit Scheduler(const Instance& instance, bool threaded_recording = false,
                       bool use_present_queue = false);
    ~Scheduler();

    /// Submits what was recorded (it signals the current tick, with `info`'s waits and
    /// signals); the next commands belong to the next tick.
    void Flush(SubmitInfo& info);
    void Flush();

    /// Attaches a timeline semaphore wait to the *current* (next-to-be-flushed) graphics
    /// submission. Used when Graphics acquires an image/buffer produced by AsyncComputeQueue.
    void AddNextSubmitWait(vk::Semaphore semaphore, u64 tick,
                           vk::PipelineStageFlags stage = vk::PipelineStageFlagBits::eAllCommands) {
        for (u32 i = 0; i < num_next_submit_waits; ++i) {
            if (next_submit_waits[i].semaphore == semaphore) {
                next_submit_waits[i].tick = std::max(next_submit_waits[i].tick, tick);
                next_submit_waits[i].stage |= stage;
                return;
            }
        }
        ASSERT(num_next_submit_waits < SubmitInfo::MaxSemaphores);
        next_submit_waits[num_next_submit_waits++] = {semaphore, tick, stage};
    }

    /// Submits and waits until the GPU has run it.
    void Finish();

    /// Waits for the GPU to complete the submissions before the current one, which is
    /// not sent: for callers that keep recording into it (the upscaler between CommandBuffer()
    /// and the end of its pass) and free resources only earlier submissions used.
    void WaitSubmittedWork() {
        const u64 tick = CurrentTick();
        if (tick > 1) {
            Wait(tick - 1);
        }
    }

    /// Waits until the GPU has finished `tick` (submitting it first if it is the current one).
    void Wait(u64 tick);

    /// Runs the deferred operations whose tick the GPU has finished.
    void PopPendingOperations();

    /// Opens a render pass with `state`, unless one with exactly it is open.
    /// `color_dont_care_mask`: non-cleared, non-resumed color attachments guaranteed to be 100%
    /// overwritten by the opening draw (`loadOp = vk::AttachmentLoadOp::eDontCare`).
    void BeginRendering(const RenderState& state, u8 color_dont_care_mask = 0);

    /// Closes the open render pass, if any.
    [[gnu::noinline]] void EndRendering();
    using EndRenderingFunc = void (*)(void*);
    void SetEndRenderingCallback(EndRenderingFunc fn, void* ctx) noexcept {
        on_end_rendering = fn;
        on_end_rendering_ctx = ctx;
    }
    void NoteEndRenderingWork() noexcept {
        has_end_rendering_work = true;
    }
    /// BB_PASS_BREAK_TRACE=1 (diagnostics): who ended a render pass that began again with the same
    /// state (a break: its attachments stored and loaded again), every 5 s.
    static void TracePassBreak(void* caller);

    /// C7b (M4-4): Waits for a single oldest in-flight GPU submission step (bounded 25 ms timeout)
    /// on the primary graphics scheduler so GPU-bound heap reclaim can free blocks without
    /// draining the entire GPU queue.
    static bool WaitOneActiveGpuStep() noexcept;

    /// Called at every submission, before it is prepared (it may add waits and signals).
    void SetSubmitCallback(SubmitFunc&& callback) {
        on_submit = std::move(callback);
    }

    /// The last render pass begun (open or not).
    const RenderState& GetRenderState() const {
        return render_state;
    }

    DynamicState& GetDynamicState() {
        return *active_dynamic_state;
    }

    static constexpr u32 kNumReorderBuckets = 4;
    static constexpr u32 kNoReorderBucket = 0xFFFFFFFFu;

    [[nodiscard]] u32 ActiveReorderBucket() const noexcept {
        return active_reorder_bucket;
    }

    [[nodiscard]] bool HasPendingReorderBuckets() const noexcept {
        return reorder_has_draws;
    }

    [[nodiscard]] bool IsReorderEligible() const noexcept {
        return is_rendering && IsRecordingDeferred() && render_state.secondary_contents == 0u &&
               !carried_scope && !Breadcrumbs::Enabled() && !DynCheck::Enabled();
    }

    /// Redirects subsequent `Record()` / `RecordData()` / `GetDynamicState()` / push-descriptor
    /// emissions for a single G-Buffer draw into bucket `b` (`0=Near, 1=Mid, 2=Far, 3=Cutout`).
    void EnterReorderBucket(u32 bucket);

    /// Restores the main recording stream immediately after the single bucketed draw completes.
    void LeaveReorderBucket() noexcept {
        active_reorder_bucket = kNoReorderBucket;
        active_dynamic_state = &dynamic_state;
    }

    /// Emits all pending bucketed draws in strict Front-to-Back (`0 -> 1 -> 2 -> 3`) order into
    /// the main chunk stream and invalidates differential state for subsequent commands.
    void FlushReorderBuckets();

    /// Returns the active push-descriptor tracker (per-bucket when redirecting, fallback otherwise).
    GfxPushStateTracker& ActivePushStateTracker(GfxPushStateTracker& fallback) noexcept;

    /// Returns and resets accumulated `[B0, B1, B2, B3, flushes]` counters for `[BB-CULL]` logging.
    void ConsumeReorderStats(std::array<u64, kNumReorderBuckets>& out_draws,
                             u64& out_flushes) noexcept;

    /// Returns the current command buffer for recording on the calling thread. With threaded
    /// recording this first waits until all commands passed to Record() are recorded, then
    /// records directly (Record() included, so callers may mix both) until the next
    /// KickRecording() or submission.
    [[gnu::noinline]] vk::CommandBuffer CommandBuffer() {
        ProducerScope producer{*this, "CommandBuffer"};
        if (reorder_has_draws) [[unlikely]] {
            FlushReorderBuckets();
        }
        if (!workers.empty() && !direct_mode) {
            EnterDirectMode();
            direct_recordings.fetch_add(1, std::memory_order_relaxed);
            TraceDirectRecording(__builtin_return_address(0));
        }
        // The caller may bind its own pipeline / push descriptors on the raw command buffer
        // (blitter, depth resolve): the next draw must rebind its graphics pipeline and descriptors.
        BumpDescriptorStateEpoch();
        EnsureSubmissionProfileOpen();
        return current_cmdbuf;
    }

    /// BB_RECORDER_TRACE=1: prints the most frequent CommandBuffer() callers every 2000 calls.
    static void TraceDirectRecording(void* caller);

    /// The recording side (current chunks, segments) is used by one thread at a time.
    /// A second thread inside it at once — or HandOver() entered from inside Record*() on the
    /// same thread (a fault handler) — is reported with both threads' names and this thread's
    /// stack: a null record_chunk/ordered_chunk crashed HandOver and SmallGuestCopy.
    class ProducerScope {
    public:
        ProducerScope(Scheduler& scheduler_, const char* where) noexcept : scheduler{scheduler_} {
            if (ProducerCheck()) {
                Enter(where);
            }
        }
        ~ProducerScope() noexcept {
            if (ProducerCheck()) {
                Leave();
            }
        }
        /// BB_PRODUCER_CHECK=1 (the launcher's crash diagnostics); off otherwise, the check
        /// costs an atomic exchange per recorded command.
        static bool ProducerCheck() noexcept {
            static const bool enabled = [] {
                const char* env = std::getenv("BB_PRODUCER_CHECK");
                return env && env[0] == '1';
            }();
            return enabled;
        }
        ProducerScope(const ProducerScope&) = delete;
        ProducerScope& operator=(const ProducerScope&) = delete;

    private:
        void Enter(const char* where) noexcept;
        void Leave() noexcept;
        Scheduler& scheduler;
        const char* previous_where = nullptr;
        bool outer = false;
    };

    /// Records `func(vk::CommandBuffer)` in order with other commands. The closure must own
    /// everything it uses (capture by value): it may run later on the recording thread.
    template <typename Func>
    void Record(Func&& func) {
        EnsureSubmissionProfileOpen();
        ProducerScope producer{*this, "Record"};
        if (workers.empty() || direct_mode) {
            func(current_cmdbuf);
            return;
        }
        if (BbToggle::Disabled(BbToggle::ThreadedRecording)) {
            EnterDirectMode();
            func(current_cmdbuf);
            return;
        }
        if (!CurrentChunk().Push(std::forward<Func>(func))) {
            RetireChunk();
            const bool pushed = CurrentChunk().Push(std::forward<Func>(func));
            ASSERT(pushed);
        }
    }

    /// Record() for a draw, dispatch or pass that runs shaders, between GPU breadcrumbs
    /// (vk_breadcrumbs.h): on a GPU hang they say which one never finished.
    template <typename Func>
    void RecordCrumb(const Breadcrumbs::Crumb& crumb, Func&& func) {
        if (!Breadcrumbs::Enabled()) {
            Record(std::forward<Func>(func));
            return;
        }
        const u32 id = Breadcrumbs::Note(crumb_stream, crumb);
        Record([func = std::forward<Func>(func), stream = crumb_stream,
                id](vk::CommandBuffer cmdbuf) mutable {
            Breadcrumbs::Mark(cmdbuf, stream, id, false);
            func(cmdbuf);
            Breadcrumbs::Mark(cmdbuf, stream, id, true);
        });
    }

    /// Waits until the submission signalling `tick` is in the queue. Another thread's
    /// submission waiting for the tick on the same queue must not go first (BB_ASYNC_SUBMIT
    /// submits from the recording threads): the queue would wait for a later submission.
    void WaitSubmitted(u64 tick) {
        u64 submitted = submitted_tick.load(std::memory_order_acquire);
        if (submitted >= tick) [[likely]] {
            return;
        }
        submitted_waiters.fetch_add(1u, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        submitted = submitted_tick.load(std::memory_order_acquire);
        while (submitted < tick) {
            Common::AtomicWait(submitted_tick, submitted, std::memory_order_acquire);
            submitted = submitted_tick.load(std::memory_order_acquire);
        }
        submitted_waiters.fetch_sub(1u, std::memory_order_release);
    }

    /// The submission signalling `tick` is in the queue already (no wait).
    [[nodiscard]] u64 SubmittedTick() const noexcept {
        return submitted_tick.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool IsSubmitted(u64 tick) const noexcept {
        return submitted_tick.load(std::memory_order_acquire) >= tick;
    }

    /// The breadcrumb stream of this scheduler, for passes recorded on CommandBuffer().
    [[nodiscard]] u32 CrumbStream() const noexcept {
        return crumb_stream;
    }

    /// True when Record() defers commands (and RecordData() copies into chunks).
    [[nodiscard]] bool IsRecordingDeferred() const noexcept {
        return !workers.empty() && !direct_mode &&
               !BbToggle::Disabled(BbToggle::ThreadedRecording);
    }

    /// Makes room for `bytes` of RecordData() plus the command that uses them in the current
    /// chunk: data and command must share a chunk, which is recycled once executed.
    void ReserveRecordData(size_t bytes) {
        if (!IsRecordingDeferred()) {
            return;
        }
        EnsureSubmissionProfileOpen();
        ASSERT(bytes + 1024 <= RecordChunk::Capacity);
        if (RecordChunk::Capacity - CurrentChunk().Size() < bytes + 1024) {
            RetireChunk();
        }
    }

    /// Copies `data` into recording storage that lives until the command that uses it has
    /// been recorded (the same chunk). With threaded recording off, returns `data` itself.
    template <typename T>
    std::span<const T> RecordData(std::span<const T> data) {
        ProducerScope producer{*this, "RecordData"};
        if (!IsRecordingDeferred() || data.empty()) {
            return data;
        }
        // Room for the data and the command that follows it, so both stay in one chunk.
        const size_t bytes = data.size_bytes();
        ReserveRecordData(bytes + alignof(T));
        auto* dst = static_cast<T*>(CurrentChunk().Allocate(bytes, alignof(T)));
        std::memcpy(dst, data.data(), bytes);
        return {dst, data.size()};
    }

    /// Phase 3.1: Uninitialized chunk allocation after a single outer `ReserveRecordData(...)`
    /// so `Pipeline::BindResources` can emit delta descriptor writes in one pass with zero
    /// intermediate scratch copies.
    template <typename T>
    T* AllocateRecordDataUnchecked(size_t count) noexcept {
        if (!IsRecordingDeferred() || count == 0) {
            return nullptr;
        }
        return static_cast<T*>(CurrentChunk().Allocate(count * sizeof(T), alignof(T)));
    }

    /// Hands recorded commands to the recording threads. Called at points where no caller holds
    /// the raw command buffer; small batches are kept. Without `force` (the end of a draw or
    /// dispatch: nothing but the dynamic state and the render pass carries over to the next
    /// command) a long enough segment is cut there, and the next one goes to another thread.
    void KickRecording(bool force = false);
    /// Fast inline per-draw kick: skips out-of-line KickRecording unless chunks rolled over,
    /// direct mode needs resuming, threshold is met, or every 8th draw.
    void KickRecordingBatched() {
        if (workers.empty() || reorder_has_draws) {
            return;
        }
        if (direct_mode || direct_segment || !full_chunks.empty() ||
            (record_chunk && record_chunk->Size() >= kick_threshold_bytes) ||
            ((++draws_since_kick & 7u) == 0u)) {
            KickRecording(false);
        }
    }
    void SetKickThresholdBytes(u32 bytes) noexcept {
        kick_threshold_bytes = bytes;
    }

    /// Work that may not span command buffers or render pass instances (an occlusion
    /// query, vk_occlusion.h). While one is set, Suspend is called before every boundary (a
    /// render pass beginning or ending, a segment cut, a direct segment, a submission) and Resume
    /// right after it; `inside_render_pass` tells where the commands they record go. Called on
    /// the recording side, as Record.
    struct CarriedScope {
        virtual void Suspend(bool inside_render_pass) = 0;
        virtual void Resume(bool inside_render_pass) = 0;
    protected:
        ~CarriedScope() = default;
    };
    void SetCarriedScope(CarriedScope* scope) {
        carried_scope = scope;
    }

    /// Waits until every recorded command is in the command buffer.
    void SyncRecording();

    /// Guest memory copies on the recording thread (small ones, RecordHostCopy) or the
    /// copy threads (BbCopy::Async) must be done before the guest learns the GPU is past them
    /// (it may then rewrite the memory, e.g. UI vertices: flickering) and before the
    /// submission that reads them. Waits for all.
    void WaitHostCopies();

    /// Guest memory [address, address + size) a host copy issued now will read (the
    /// source of a deferred upload or rename). WaitHostCopiesFor waits only for these.
    void NoteHostCopySource(u64 address, u64 size);
    void NoteHostCopySources(std::span<const std::pair<u64, u64>> ranges);
    /// Waits for the host copies when one of them may still read [address, address + size): a
    /// write there (the command processor's WRITE_DATA/DMA) must not change what they copy.
    /// Writes elsewhere do not wait (the hardware's command processor writes do not wait for
    /// earlier draws either).
    void WaitHostCopiesFor(u64 address, u64 size);

    /// Runs `copy` on a recording thread in order with the commands, the other host copies and
    /// the signals of SignalAfterHostCopies (the threads spin for work anyway, so small copies cost no wakeup);
    /// WaitHostCopies() covers it.
    template <typename Func>
    void RecordHostCopy(Func&& copy) {
        RecordOrdered([copy = std::forward<Func>(copy), this, seq = ++host_copies_issued] {
            copy();
            host_copies_done.store(seq, std::memory_order_release);
        });
    }

    /// Phase 3.4: Zero-heap-allocation `RecordHostCopy` storing variable-length slice metadata
    /// directly inside `OrderedChunk()` alongside the deferred command closure.
    template <typename T, typename Func>
    void RecordHostCopyWithData(std::span<const T> data, Func&& copy) {
        ProducerScope producer{*this, "RecordOrdered"};
        const u64 seq = ++host_copies_issued;
        if (OrderedInline()) {
            copy(data);
            host_copies_done.store(seq, std::memory_order_release);
            return;
        }
        if (BbToggle::Disabled(BbToggle::ThreadedRecording)) {
            EnterDirectMode();
            copy(data);
            host_copies_done.store(seq, std::memory_order_release);
            return;
        }
        std::span<const T> chunk_span{};
        const size_t bytes = data.size_bytes();
        if (bytes != 0) {
            ASSERT(bytes + alignof(T) + 512 <= RecordChunk::Capacity);
            if (RecordChunk::Capacity - OrderedChunk().Size() < bytes + alignof(T) + 512) {
                if (!OrderedChunk().Empty()) {
                    auto full = AcquireChunk();
                    ordered_chunk.swap(full);
                    ordered_full.push_back(std::move(full));
                }
            }
            auto* dst = static_cast<T*>(OrderedChunk().Allocate(bytes, alignof(T)));
            ASSERT(dst != nullptr);
            std::memcpy(dst, data.data(), bytes);
            chunk_span = {dst, data.size()};
        }
        auto command = [copy, chunk_span, this, seq](vk::CommandBuffer) mutable {
            copy(chunk_span);
            host_copies_done.store(seq, std::memory_order_release);
        };
        if (!OrderedChunk().Push(std::move(command))) {
            auto full = AcquireChunk();
            ordered_chunk.swap(full);
            ordered_full.push_back(std::move(full));
            if (bytes != 0) {
                auto* dst2 = static_cast<T*>(OrderedChunk().Allocate(bytes, alignof(T)));
                ASSERT(dst2 != nullptr);
                std::memcpy(dst2, chunk_span.data(), bytes);
                chunk_span = {dst2, data.size()};
            }
            auto retry_cmd = [copy = std::forward<Func>(copy), chunk_span, this,
                              seq](vk::CommandBuffer) mutable {
                copy(chunk_span);
                host_copies_done.store(seq, std::memory_order_release);
            };
            const bool pushed = OrderedChunk().Push(std::move(retry_cmd));
            ASSERT(pushed);
        }
    }

    /// Runs `signal` once the guest memory copies issued so far are done, without
    /// waiting here: the recording thread reaches it after the copies queued before it and hands
    /// it to the copy threads' completion (BbCopy::AfterCopies).
    void SignalAfterHostCopies(std::function<void()> signal, bool force_kick = true);

    /// True on the producer thread (Stage B) when zero RecordHostCopy tasks, zero BbCopy async
    /// tasks/batches, and zero earlier deferred signals are pending, allowing EoP/query labels
    /// to write directly inline without std::function heap allocations or mutex round-trips.
    [[nodiscard]] bool CanSignalAfterHostCopiesInline() const noexcept {
        return host_copies_done.load(std::memory_order_acquire) >= host_copies_issued &&
               deferred_signals_done->load(std::memory_order_acquire) >=
                   deferred_signals_issued.load(std::memory_order_relaxed) &&
               !BbCopy::HasPending();
    }

    template <typename Func>
    void SignalAfterHostCopiesFast(Func&& signal, bool force_kick = true) {
        if (CanSignalAfterHostCopiesInline()) [[likely]] {
            signal();
            return;
        }
        SignalAfterHostCopies(std::function<void()>(std::forward<Func>(signal)), force_kick);
    }

    /// Before a guest-visible write that is not deferred (WriteData, end-of-shader
    /// fences, flip): waits until every signal handed to SignalAfterHostCopies ran, so that
    /// the write cannot overtake an earlier fence. Otherwise the guest, seeing the later value,
    /// may free memory the earlier fence then writes into (corrupted heap, guest fault).
    void WaitDeferredSignals();

    /// Defers the BB_FRAMES_AHEAD wait until after the frame's final EOP and GpuIdle signals.
    void DeferFrameWait(u64 tick) {
        WaitPendingFrame();
        pending_frame_wait_tick.store(tick, std::memory_order_release);
    }

    /// Waits for any deferred BB_FRAMES_AHEAD tick.
    void WaitPendingFrame();

    /// Shared-graphics-queue strict `Draw(N) -> Blit(N) -> Draw(N+1)` ordering gate.
    void SetRequiredPresentOrderSeq(u64 seq) noexcept {
        present_order_gate.SetRequiredSeq(seq);
    }
    void NotifyPresentBlitSubmitted(u64 seq) noexcept {
        present_order_gate.NotifyBlitSubmitted(seq);
    }
    /// Briefly yields (~40-80 us, capped at `max_wait_us`) so `bb:VkSubmit` can dispatch the
    /// already-recorded batch gated on `released_seq` onto the shared graphics queue BEFORE
    /// `bb:Present` locks `submit_mutex` for `vkQueuePresentKHR`. Returns immediately if no batch
    /// is waiting on `<= released_seq`.
    void YieldForGatedPendingSubmits(u64 released_seq, u32 max_wait_us = 400u) noexcept;
    void DisablePresentOrderGate() noexcept {
        present_order_gate.Disable();
    }

    /// Whether a render pass with exactly this state is open.
    /// A render pass instance is open in the command stream.
    [[nodiscard]] bool IsRendering() const noexcept {
        return is_rendering;
    }

    /// N2.2 / Phase 3.1: Granular state epochs so compute dispatches (which share only the
    /// 128-byte push-constant bank and leave `eGraphics` pipelines, push descriptors, vertex/index
    /// bindings, and dynamic state intact per Vulkan 1.3 §14.2.2) only invalidate push constants.
    [[nodiscard]] u64 DescriptorStateEpoch() const noexcept {
        return descriptor_state_epoch;
    }
    [[nodiscard]] u64 GraphicsDescriptorEpoch() const noexcept {
        return graphics_desc_epoch;
    }
    [[nodiscard]] u64 PushConstantsEpoch() const noexcept {
        return push_constants_epoch;
    }
    void BumpDescriptorStateEpoch() noexcept {
        ++descriptor_state_epoch;
        ++graphics_desc_epoch;
        ++push_constants_epoch;
    }
    void BumpGraphicsDescriptorEpoch() noexcept {
        ++graphics_desc_epoch;
        ++push_constants_epoch;
    }
    void BumpPushConstantsEpoch() noexcept {
        ++push_constants_epoch;
    }

    [[nodiscard]] bool HasPendingWork() const noexcept {
        return current_segment != 0 || direct_segment ||
               (batch && batch->handed[0] != 0) || !full_chunks.empty() ||
               (record_chunk && !record_chunk->Empty());
    }

    [[nodiscard]] bool IsRenderingWith(const RenderState& state) const {
        return is_rendering && render_state == state;
    }

    /// Whether BeginRendering(state) would start a new render pass.
    [[nodiscard]] bool WillBeginRendering(const RenderState& state) const {
        return !(is_rendering && render_state == state);
    }

    /// CommandBuffer() calls that waited for a recording thread (BB_FRAME_STATS).
    static inline std::atomic<u64> direct_recordings{0};
    /// Command buffer segments submitted (BB_FRAME_STATS: segments per submission).
    static inline std::atomic<u64> recorded_segments{0};
    static inline std::atomic<u64> recorded_submissions{0};

    /// The tick the commands recorded now will signal.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return work_semaphore.CurrentTick();
    }

    /// Whether the GPU has finished `tick` (asks the driver when the last answer was no).
    /// BB_GPU_PROFILE: the next submission ends a frame (the gap after it holds the presenter's
    /// own submission).
    void NoteFrameEndSubmission() noexcept {
        frame_end_submission = true;
    }

    [[nodiscard]] bool IsFree(u64 tick) noexcept {
        if (work_semaphore.IsFree(tick)) {
            return true;
        }
        work_semaphore.Refresh();
        return work_semaphore.IsFree(tick);
    }

    /// The timeline semaphore the submissions signal.
    [[nodiscard]] Semaphore* GetWorkSemaphore() noexcept {
        return &work_semaphore;
    }

    /// Runs `func` once the GPU has finished the current tick: at a later submission or
    /// PopPendingOperations, on the recording side.
    void DeferOperation(Common::UniqueFunction<void>&& func) {
        std::scoped_lock lk{pending_ops_mutex};
        pending_ops.push_back({std::move(func), CurrentTick()});
        num_pending_ops.fetch_add(1, std::memory_order_release);
    }

    /// Runs `func` as soon as the GPU has finished the current tick, on a thread of its own.
    void DeferPriorityOperation(Common::UniqueFunction<void>&& func) {
        {
            std::scoped_lock lk{priority_ops_mutex};
            priority_ops.push_back({std::move(func), CurrentTick()});
        }
        priority_ops_cv.notify_one();
    }

    /// Held around every queue submission and present (the queue is shared).
    static std::mutex submit_mutex;

private:
    static constexpr u32 MaxSegments = SubmissionBatch::MaxSegments;

    /// A recording thread. It owns a command pool (worker 0: the scheduler's) and records the
    /// segments i with i % workers.size() == its index.
    struct Worker {
        CommandPool* pool{};
        std::unique_ptr<CommandPool> own_pool;
        std::deque<std::unique_ptr<RecordChunk>> queue; ///< guarded by recorder_mutex
        std::atomic<size_t> queued{0};                  ///< queue.size() for lock-free polling
        bool busy = false;     ///< running a chunk (guarded by recorder_mutex)
        bool sleeping = false; ///< waiting on cv (guarded by recorder_mutex)
        std::condition_variable_any cv;
        std::jthread thread;
    };

    void AllocateWorkerCommandBuffers();
    SubmissionBatch* AcquireBatch();
    /// BB_ASYNC_SUBMIT: hands the submission to the recording threads (it goes out once its
    /// segments are recorded) instead of waiting for them here.
    void SubmitAsync(SubmitInfo& info);

    std::unique_ptr<RecordChunk> AcquireChunk();

    /// Moves the full current chunk aside; a new one takes its place (swapped in: never null).
    void RetireChunk() {
        if (active_reorder_bucket < kNumReorderBuckets) [[unlikely]] {
            RetireBucketChunk(active_reorder_bucket);
            return;
        }
        ProducerScope producer{*this, "RetireChunk"};
        auto full = AcquireChunk();
        record_chunk.swap(full);
        if (full) {
            segment_bytes += full->Size();
            full_chunks.push_back(std::move(full));
        }
    }

    /// The current chunks, never null: replacements are swapped in, so a fault handler that
    /// records on this thread while one is replaced still finds one; a null one (a build without
    /// that, issue #100: a read of RecordChunk::Capacity at address 0x20000) is replaced here.
    RecordChunk& CurrentChunk() {
        if (active_reorder_bucket < kNumReorderBuckets) [[unlikely]] {
            return CurrentBucketChunk(active_reorder_bucket);
        }
        if (!record_chunk) [[unlikely]] {
            record_chunk = AcquireChunk();
        }
        return *record_chunk;
    }
    RecordChunk& OrderedChunk() {
        if (!ordered_chunk) [[unlikely]] {
            ordered_chunk = AcquireChunk();
        }
        return *ordered_chunk;
    }

    /// Waits for the recording threads, then records on this thread into the current segment's
    /// command buffer until the next KickRecording(). With BB_ASYNC_SUBMIT, into a
    /// segment of its own instead, without waiting (direct_segment).
    void EnterDirectMode();

    /// Ends the direct segment (this thread's command buffer); the next commands go to a new
    /// segment of the recording threads.
    void LeaveDirectSegment();

    /// Whether ordered tasks run on the calling thread right away: no recording threads, or
    /// direct mode after waiting for them (not a direct segment: earlier tasks may be queued).
    [[nodiscard]] bool OrderedInline() const noexcept {
        return workers.empty() || (direct_mode && !direct_segment);
    }

    /// Cuts the command stream after the current segment when it is long enough.
    void MaybeSplit();

    /// Hands the current segment's chunks and the ordered chunks to the recording threads.
    void HandOver();

    /// Runs `func()` on a recording thread, in order with the other ordered tasks (guest memory
    /// copies and the fence signals after them) and after every command recorded before it, in
    /// all segments: the guest sees its fences no earlier than in 0.2. Fences signalled ahead of
    /// the queued recording coincided with frequent guest heap corruption (guest offset
    /// 0x263b8e7: 3 of 4 soak runs instead of none).
    template <typename Func>
    void RecordOrdered(Func&& func) {
        ProducerScope producer{*this, "RecordOrdered"};
        if (reorder_has_draws) [[unlikely]] {
            FlushReorderBuckets();
        }
        if (OrderedInline()) {
            func();
            return;
        }
        if (BbToggle::Disabled(BbToggle::ThreadedRecording)) {
            EnterDirectMode();
            func();
            return;
        }
        auto command = [func = std::forward<Func>(func)](vk::CommandBuffer) mutable { func(); };
        if (!OrderedChunk().Push(std::move(command))) {
            auto full = AcquireChunk();
            ordered_chunk.swap(full);
            ordered_full.push_back(std::move(full));
            const bool pushed = OrderedChunk().Push(std::move(command));
            ASSERT(pushed);
        }
    }

    [[nodiscard]] bool RecordingIdle() const; ///< with recorder_mutex held

    /// Whether the oldest ordered chunk may run: the commands handed over before it are
    /// recorded (with recorder_mutex held).
    [[nodiscard]] bool OrderedReady() const;

    void RecorderThread(std::stop_token stoken, u32 index);

    void SubmitExecution(SubmitInfo& info);

    void PriorityOpsThread(std::stop_token stop);
    /// Submits `cmdbufs` with `info`'s waits and signals (submit_mutex held).
    void QueueSubmit(std::span<const vk::CommandBuffer> cmdbufs, SubmitInfo& info);

private:
    const Instance& instance;
    vk::Queue submit_queue;
    bool uses_dedicated_present_queue = false;
    u32 crumb_stream = 0; ///< GPU breadcrumbs (vk_breadcrumbs.h)
    Semaphore work_semaphore;
    struct ReorderBucket {
        std::vector<std::unique_ptr<RecordChunk>> chunks;
        std::unique_ptr<RecordChunk> current;
        DynamicState dyn_state;
        GfxPushStateTracker push_state;
    };
    struct GBufReorderState {
        std::array<ReorderBucket, kNumReorderBuckets> buckets;
        std::array<u64, kNumReorderBuckets> stat_draws{};
        u64 stat_flushes{0};
    };
    RecordChunk& CurrentBucketChunk(u32 bucket);
    void RetireBucketChunk(u32 bucket);

    CommandPool command_pool;
    DynamicState dynamic_state;
    DynamicState* active_dynamic_state = &dynamic_state;
    std::unique_ptr<GBufReorderState> gbuf_reorder;
    u32 active_reorder_bucket = kNoReorderBucket;
    bool reorder_has_draws = false;
    SubmitFunc on_submit{};
    struct PendingSubmitWait {
        vk::Semaphore semaphore{};
        u64 tick = 0;
        vk::PipelineStageFlags stage = vk::PipelineStageFlagBits::eAllCommands;
    };
    std::array<PendingSubmitWait, SubmitInfo::MaxSemaphores> next_submit_waits{};
    u32 num_next_submit_waits = 0;
    EndRenderingFunc on_end_rendering = nullptr;
    void* on_end_rendering_ctx = nullptr;
    bool has_end_rendering_work = false;
    vk::CommandBuffer current_cmdbuf;
    struct PendingOp {
        Common::UniqueFunction<void> callback;
        u64 gpu_tick;
    };
    /// Operations may defer more operations while they run: a recursive mutex.
    std::deque<PendingOp> pending_ops;
    std::recursive_mutex pending_ops_mutex;
    u32 pending_polls = 0;
    std::atomic<u32> num_pending_ops{0}; ///< pending_ops.size(), checked without the lock
    std::deque<PendingOp> priority_ops;
    std::mutex priority_ops_mutex;
    std::condition_variable_any priority_ops_cv;
    std::jthread priority_ops_thread;
    RenderState render_state;
    bool is_rendering = false;
    u64 descriptor_state_epoch = 1;
    u64 graphics_desc_epoch = 1;
    u64 push_constants_epoch = 1;
    // Threaded recording. Commands go into chunks of the current segment; segments are
    // recorded in parallel, each into its own command buffer, and a submission runs their
    // command buffers in order. Guest memory copies and fence signals go into ordered chunks,
    // which one recording thread at a time runs in order, each once the commands handed over
    // before it are recorded.
    std::vector<std::unique_ptr<Worker>> workers; ///< empty: recording on the calling thread
    /// The current submission's segments and the chunks of each handed to the recording threads
    /// and recorded (guarded by recorder_mutex); with BB_ASYNC_SUBMIT earlier ones may still be
    /// in flight (free_batches: those submitted).
    SubmissionBatch* batch = nullptr;
    std::vector<std::unique_ptr<SubmissionBatch>> all_batches;
    std::vector<SubmissionBatch*> free_batches; ///< guarded by recorder_mutex
    bool frame_end_submission = false;
    bool submission_profile_open = false;
    void EnsureSubmissionProfileOpen() {
        if (!submission_profile_open) [[unlikely]] {
            OpenSubmissionProfile();
        }
    }
    void OpenSubmissionProfile();
    u32 submission_in_frame = 0; ///< BB_GPU_PROFILE: submissions since the frame's last one
    bool async_submit = false; ///< BB_ASYNC_SUBMIT (default on)
    alignas(64) std::atomic<u64> submitted_tick{0}; ///< the last tick handed to the queue (WaitSubmitted)
    std::atomic<u32> submitted_waiters{0};          ///< threads blocked in WaitSubmitted()
    u32 current_segment = 0;
    std::atomic<u32> active_worker{0}; ///< the worker of current_segment (it spins for work)
    size_t segment_bytes = 0;          ///< closures of the current segment handed over or retired
    size_t split_bytes = 0;            ///< segment length at which the stream is cut
    u32 kick_threshold_bytes = 16 * 1024; ///< chunk bytes before handing over to `bb:VkRecorder`
    u32 draws_since_kick = 0;          ///< per-draw counter for KickRecordingBatched()
    bool resume_rendering = false;     ///< a cut closed the render pass with render_state
    void* pass_end_caller = nullptr;   ///< BB_PASS_BREAK_TRACE: who ended the last render pass
    std::unique_ptr<RecordChunk> record_chunk;
    std::vector<std::unique_ptr<RecordChunk>> full_chunks;
    std::unique_ptr<RecordChunk> ordered_chunk;
    std::vector<std::unique_ptr<RecordChunk>> ordered_full;
    std::mutex recorder_mutex;
    std::condition_variable_any recorder_idle_cv;
    u32 recorder_idle_waiters = 0; ///< threads waiting in SyncRecording() (guarded by recorder_mutex)
    std::deque<std::unique_ptr<RecordChunk>> ordered_queue; ///< guarded by recorder_mutex
    std::atomic<size_t> ordered_queued{0};
    bool ordered_running = false; ///< a thread runs ordered chunks (guarded by recorder_mutex)
    std::vector<std::unique_ptr<RecordChunk>> free_chunks;
    bool direct_mode = false; ///< the command buffer is recorded on the caller's thread
    /// Direct_mode in a segment of its own (direct_pool), the recording threads going on
    /// with the segments before it.
    bool direct_segment = false;
    CarriedScope* carried_scope = nullptr;
    void CarrySuspend(bool inside_render_pass) {
        if (carried_scope) {
            carried_scope->Suspend(inside_render_pass);
        }
    }
    void CarryResume(bool inside_render_pass) {
        if (carried_scope) {
            carried_scope->Resume(inside_render_pass);
        }
    }
    std::unique_ptr<CommandPool> direct_pool; ///< used by the producer thread only
    u64 host_copies_issued = 0;
    std::atomic<u64> host_copies_done{0};
    /// Host copy sources by 64 KiB granule in a direct-mapped table: a slot is pending while its
    /// note is newer than the last completed WaitHostCopies; a slot two granules share is a
    /// wildcard (any granule mapping there counts as pending).
    struct HostCopySlot {
        u64 granule = 0;
        u64 seq = 0;
    };
    static constexpr u32 HostCopySlots = 4096;
    static constexpr u64 HostCopyWildcard = ~u64(0);
    std::mutex host_copy_sources_mutex;
    std::array<HostCopySlot, HostCopySlots> host_copy_slots{};
    u64 host_copy_source_seq = 0;
    u64 host_copy_sources_done = 0;  ///< notes up to this one are copied
    u64 host_copy_big_seq = 0;       ///< last note too large for the table (counts as everywhere)
    std::atomic<u64> deferred_signals_issued{0}; ///< by the thread recording (A or B)
    std::atomic<u32> producer_tid{0};                 ///< ProducerScope: the thread inside
    std::atomic<const char*> producer_where{nullptr}; ///< and where
    std::shared_ptr<std::atomic<u64>> deferred_signals_done =
        std::make_shared<std::atomic<u64>>(0);
    std::atomic<u64> pending_frame_wait_tick{0};
    PresentPacing::SharedQueueBlitOrderGate present_order_gate{};

    /// Non-blocking ordered submitter (`bb:VkSubmit`, lazily spawned only when `present_order_gate`
    /// is not yet satisfied at `SubmitAsync` time): lets `bb:VkRecorder` finish recording every
    /// submission of Frame `N+1` in parallel while `bb:VkSubmit` sleeps on `present_order_gate`
    /// and fires the pre-recorded `vkQueueSubmit` calls in strict FIFO order the instant the gate
    /// opens. Unsatisfied-free paths (capped/FIFO/NVIDIA/Linux) stay inline with zero thread hop.
    struct PendingSubmit {
        SubmissionBatch* submitted = nullptr;
        std::array<vk::CommandBuffer, MaxSegments> cmdbufs{};
        u32 count = 0;
        SubmitInfo info{};
        u64 tick = 0;
        u64 req_present_seq = 0;
    };
    void ExecutePreparedSubmit(SubmissionBatch* submitted,
                               std::span<const vk::CommandBuffer> cmdbufs, SubmitInfo& info,
                               u64 tick);
    void ExecutePreparedSubmits(std::span<SubmissionBatch* const> submitted_batches,
                                std::span<const vk::CommandBuffer> cmdbufs, SubmitInfo& info,
                                u64 tick);
    void AsyncSubmitThread(std::stop_token stoken);
    void DrainPendingSubmits();

    std::mutex pending_submits_mutex;
    std::condition_variable_any pending_submits_cv;
    std::condition_variable pending_submits_idle_cv;
    std::deque<PendingSubmit> pending_submits;
    bool pending_submits_busy = false;
    u64 pending_submits_last_gate_seq = 0;
    std::jthread pending_submits_thread;
};

} // namespace Vulkan

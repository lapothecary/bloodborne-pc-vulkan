// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_timeline.h"
#include "render/scheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include <dlfcn.h>
#include <execinfo.h>
#include <unistd.h>

#include "bbport_copy.h"
#include "bbport_sections.h"
#include "bbport_threads.h"
#include "bbport_toggles.h"
#include "bbport_wait_trace.h"
#include "common/thread.h"
#include "render/vk_gpu_profiler.h"
#include "vulkan/instance.h"
#include "vulkan/low_latency.h"

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

namespace {
// ProducerScope state of this thread: the producer function it is in (any scheduler).
thread_local const char* producer_scope_where = nullptr;
std::atomic<u32> producer_reports{0};

/// Names a thread of this process (its comm).
std::string ThreadName(u32 tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
    std::string name = "?";
    if (FILE* file = std::fopen(path, "r")) {
        char buffer[32]{};
        if (std::fgets(buffer, sizeof(buffer), file)) {
            name = buffer;
            if (!name.empty() && name.back() == '\n') {
                name.pop_back();
            }
        }
        std::fclose(file);
    }
    return name;
}

void ReportProducer(const char* what, u32 other, const char* other_where, const char* where) {
    if (producer_reports.fetch_add(1, std::memory_order_relaxed) >= 8) {
        return;
    }
    const u32 self = u32(gettid());
    std::fprintf(stderr,
                 "Scheduler: %s: thread %u (%s) entering %s while thread %u (%s) is in %s\n",
                 what, self, ThreadName(self).c_str(), where, other, ThreadName(other).c_str(),
                 other_where ? other_where : "?");
    void* frames[24];
    const int depth = backtrace(frames, 24);
    backtrace_symbols_fd(frames, depth, 2);
}
} // namespace

void Scheduler::ProducerScope::Enter(const char* where) noexcept {
    previous_where = producer_scope_where;
    static thread_local const u32 tid = u32(gettid());
    producer_scope_where = where;
    u32 expected = 0;
    if (scheduler.producer_tid.compare_exchange_strong(expected, tid,
                                                       std::memory_order_acq_rel)) {
        outer = true;
        scheduler.producer_where.store(where, std::memory_order_relaxed);
        return;
    }
    if (expected != tid) {
        ReportProducer("CONCURRENT recording", expected,
                       scheduler.producer_where.load(std::memory_order_relaxed), where);
    }
}

void Scheduler::ProducerScope::Leave() noexcept {
    producer_scope_where = previous_where;
    if (outer) {
        scheduler.producer_tid.store(0, std::memory_order_release);
    }
}

namespace {

std::mutex g_primary_gfx_sched_mu;
Scheduler* g_primary_gfx_sched = nullptr;

/// Vulkan recording threads: BB_VK_RECORD_THREADS, default 1. A single unified recording
/// stream preserves `GfxPushStateTracker` push-descriptor delta deduplication across the whole
/// frame (`DscSav: 54-62%` vs `28%` when fragmented across 48 KiB multi-thread segments).
u32 RecordingThreadCount() {
    if (const char* env = std::getenv("BB_VK_RECORD_THREADS")) {
        return std::clamp(std::atoi(env), 1, 8);
    }
    return 1;
}

vk::CommandBuffer BeginCommandBuffer(CommandPool& pool) {
    const vk::CommandBuffer cmdbuf = pool.Commit();
    Check(cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
    if (DynCheck::Enabled()) {
        DynCheck::Begin(cmdbuf);
    }
    return cmdbuf;
}

} // namespace

Scheduler::Scheduler(const Instance& instance, bool threaded_recording, bool use_present_queue)
    : instance{instance},
      submit_queue{(use_present_queue && instance.HasDedicatedPresentGraphicsQueue())
                       ? instance.GetPresentQueue()
                       : instance.GetGraphicsQueue()},
      uses_dedicated_present_queue{use_present_queue &&
                                   instance.HasDedicatedPresentGraphicsQueue()},
      work_semaphore{instance}, command_pool{instance, &work_semaphore} {
    crumb_stream = Breadcrumbs::NewStream(
        instance, threaded_recording ? "draws: game and presenter" : "presentation");
    // BB_VK_RECORD_THREAD=0 records on the calling thread.
    const char* env = std::getenv("BB_VK_RECORD_THREAD");
    if (threaded_recording && !(env && env[0] == '0')) {
        record_chunk = AcquireChunk();
        ordered_chunk = AcquireChunk();
        // G3.1: After N3.2 shrank DrawRecord closures from 712 B to 24 B, a full 2,180-draw frame
        // With compact 24 B draw closures (N3.2+), a ~2200-draw frame across 2 submissions
        // totals ~85-100 KiB of closures. Segments of 48 KiB (cut strictly between render passes
        // in MaybeSplit) keep ~1.4 cmdbufs/submission without excessive descriptor epoch resets.
        const char* segment_kb = std::getenv("BB_VK_SEGMENT_KB");
        split_bytes = size_t(segment_kb ? std::max(1, std::atoi(segment_kb)) : 48) * 1024;
        const u32 count = RecordingThreadCount();
        for (u32 i = 0; i < count; ++i) {
            auto worker = std::make_unique<Worker>();
            if (i == 0) {
                worker->pool = &command_pool;
            } else {
                worker->own_pool = std::make_unique<CommandPool>(instance, &work_semaphore);
                worker->pool = worker->own_pool.get();
            }
            workers.push_back(std::move(worker));
        }
        for (u32 i = 0; i < count; ++i) {
            workers[i]->thread =
                std::jthread(std::bind_front(&Scheduler::RecorderThread, this), i);
        }
        std::printf("GPU: %u Vulkan recording thread%s, segments of %zu KiB\n", count,
                    count == 1 ? "" : "s", split_bytes / 1024);
    }
    // bbport BB_ASYNC_SUBMIT (default on; 0: off): submissions go out from the recording threads
    // once their segments are recorded, instead of this thread waiting for them (~65 us each).
    if (!workers.empty()) {
        const char* async = std::getenv("BB_ASYNC_SUBMIT");
        async_submit = !async || async[0] != '0';
        if (async_submit) {
            std::printf("GPU: submissions go out from the recording threads (BB_ASYNC_SUBMIT)\n");
        }
    }
    AllocateWorkerCommandBuffers();
    priority_ops_thread = std::jthread(std::bind_front(&Scheduler::PriorityOpsThread, this));
    if (threaded_recording) {
        std::scoped_lock lk{g_primary_gfx_sched_mu};
        g_primary_gfx_sched = this;
    }
}

Scheduler::~Scheduler() {
    {
        std::scoped_lock lk{g_primary_gfx_sched_mu};
        if (g_primary_gfx_sched == this) {
            g_primary_gfx_sched = nullptr;
        }
    }
    present_order_gate.Disable();
    if (!workers.empty()) {
        SyncRecording();
        for (auto& worker : workers) {
            worker->thread.request_stop(); // wakes its wait on worker->cv
        }
        for (auto& worker : workers) {
            worker->thread.join();
        }
    }
    if (pending_submits_thread.joinable()) {
        DrainPendingSubmits();
        pending_submits_thread.request_stop();
        pending_submits_cv.notify_all();
        pending_submits_thread.join();
    }
}

bool Scheduler::WaitOneActiveGpuStep() noexcept {
    static const bool kEnabled = [] {
        const char* env = std::getenv("BB_GPU_HEAP_STEP_WAIT");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    if (!kEnabled) {
        return false;
    }
    std::unique_lock lk{g_primary_gfx_sched_mu};
    Scheduler* sched = g_primary_gfx_sched;
    if (!sched) {
        return false;
    }
    const u64 cur = sched->work_semaphore.CurrentTick();
    sched->work_semaphore.Refresh();
    const u64 done = sched->work_semaphore.KnownGpuTick();
    if (done + 1u < cur) {
        return sched->work_semaphore.WaitTimeout(done + 1u, 25'000'000ULL);
    }
    // No GPU submission currently in flight (deferred frees may still be queued in DrawPipe).
    lk.unlock();
    std::this_thread::sleep_for(std::chrono::microseconds(250));
    return true;
}

void Scheduler::BeginRendering(const RenderState& state, u8 color_dont_care_mask) {
    if (is_rendering && render_state == state) {
        return;
    }
    // A cut of the command stream (MaybeSplit) closed this render pass: it goes on in the next
    // command buffer, its attachments not cleared again.
    const bool resume = resume_rendering && !is_rendering && render_state == state;
    if (!is_rendering && render_state == state && pass_end_caller) {
        TracePassBreak(pass_end_caller);
    }
    resume_rendering = false;
    EndRendering();
    CarrySuspend(false);
    GpuProfiler::HudOnBeginRendering(this);
    is_rendering = true;
    render_state = state;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        render_state.color_attachments[i].is_clear = 0;
        render_state.color_attachments[i].clear_value = {};
    }
    render_state.depth_stencil_attachment.depth_clear = false;
    render_state.depth_stencil_attachment.stencil_clear = false;
    render_state.depth_stencil_attachment.clear_value = {};

    // Owned by the recorded closure (it may run later, on a recording thread).
    struct Pass {
        std::array<vk::RenderingAttachmentInfo, 8> colors;
        vk::RenderingAttachmentInfo depth;
        vk::RenderingAttachmentInfo stencil;
        vk::RenderingInfo info;
        void Begin(vk::CommandBuffer cmdbuf) {
            info.pColorAttachments = colors.data();
            info.pDepthAttachment = info.pDepthAttachment ? &depth : nullptr;
            info.pStencilAttachment = info.pStencilAttachment ? &stencil : nullptr;
            cmdbuf.beginRendering(info);
        }
    } pass{};
    const auto load = [resume](bool clear) {
        return clear && !resume ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
    };
    bool any_dont_care = false;
    for (u32 i = 0; i < state.num_color_attachments; ++i) {
        const auto& color = state.color_attachments[i];
        vk::AttachmentLoadOp color_load = load(color.is_clear);
        if (!resume && !color.is_clear && (color_dont_care_mask & (1u << i)) != 0) {
            color_load = vk::AttachmentLoadOp::eDontCare;
            any_dont_care = true;
        }
        pass.colors[i] = {
            .imageView = color.image_view,
            .imageLayout = color.image_layout,
            .loadOp = color_load,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = {.color = {.uint32 = color.clear_value}},
        };
    }
    if (!resume && state.num_color_attachments > 0) {
        BbStats::total_render_passes.fetch_add(1, std::memory_order_relaxed);
        if (any_dont_care) {
            BbStats::dont_care_passes.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto& ds = state.depth_stencil_attachment;
    const bool depth_readonly =
        ds.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
        ds.image_layout == vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal ||
        ds.image_layout == vk::ImageLayout::eDepthReadOnlyOptimal;
    const bool stencil_readonly =
        ds.image_layout == vk::ImageLayout::eDepthStencilReadOnlyOptimal ||
        ds.image_layout == vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal ||
        ds.image_layout == vk::ImageLayout::eStencilReadOnlyOptimal;
    pass.depth = {
        .imageView = ds.image_view,
        .imageLayout = ds.image_layout,
        .loadOp = load(ds.depth_clear),
        .storeOp = (depth_readonly && !ds.depth_clear) ? vk::AttachmentStoreOp::eNone
                                                       : vk::AttachmentStoreOp::eStore,
        .clearValue = {.depthStencil = {.depth = std::bit_cast<float>(ds.clear_value[0])}},
    };
    pass.stencil = pass.depth;
    pass.stencil.loadOp = load(ds.stencil_clear);
    pass.stencil.storeOp = (stencil_readonly && !ds.stencil_clear) ? vk::AttachmentStoreOp::eNone
                                                                   : vk::AttachmentStoreOp::eStore;
    pass.stencil.clearValue = vk::ClearValue{.depthStencil = {.stencil = ds.clear_value[1]}};
    pass.info = {
        .flags = state.secondary_contents ? vk::RenderingFlagBits::eContentsSecondaryCommandBuffers
                                          : vk::RenderingFlags{},
        .renderArea = {{0, 0}, {state.width, state.height}},
        .layerCount = state.num_layers,
        .colorAttachmentCount = state.num_color_attachments,
        .pDepthAttachment = (ds.has_depth && ds.image_view) ? &pass.depth : nullptr,
        .pStencilAttachment = (ds.has_stencil && ds.image_view) ? &pass.stencil : nullptr,
    };
    if (workers.empty()) {
        EnsureSubmissionProfileOpen();
        pass.Begin(current_cmdbuf);
    } else {
        Record([pass](vk::CommandBuffer cmdbuf) mutable { pass.Begin(cmdbuf); });
    }
    if (state.secondary_contents == 0u) {
        CarryResume(true);
    }
}

void Scheduler::EndRendering() {
    if (reorder_has_draws) [[unlikely]] {
        FlushReorderBuckets();
    }
    if (!is_rendering) {
        if (has_end_rendering_work) [[unlikely]] {
            resume_rendering = false;
            has_end_rendering_work = false;
            if (on_end_rendering) {
                on_end_rendering(on_end_rendering_ctx);
            }
        }
        return;
    }
    static const bool trace = [] {
        const char* env = std::getenv("BB_PASS_BREAK_TRACE");
        return env && env[0] == '1';
    }();
    if (trace) {
        pass_end_caller = __builtin_return_address(0);
    }
    if (render_state.secondary_contents == 0u) {
        CarrySuspend(true);
    }
    is_rendering = false;
    Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endRendering(); });
    CarryResume(false);
    if (has_end_rendering_work) {
        has_end_rendering_work = false;
        if (on_end_rendering) {
            on_end_rendering(on_end_rendering_ctx);
        }
    }
}

void Scheduler::TracePassBreak(void* caller) {
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 breaks = 0;
    static auto last = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    ++callers[caller];
    ++breaks;
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(5)) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    std::printf("Render pass breaks (the same pass begun again): %llu in %.0f s\n",
                static_cast<unsigned long long>(breaks),
                std::chrono::duration<double>(now - last).count());
    for (size_t i = 0; i < std::min<size_t>(top.size(), 10); ++i) {
        Dl_info info{};
        dladdr(top[i].second, &info);
        std::printf("Render pass break caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
    breaks = 0;
    last = now;
}

void Scheduler::TraceDirectRecording(void* caller) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_RECORDER_TRACE");
        return env && env[0] == '1';
    }();
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<void*, u64> callers;
    static u64 calls;
    std::scoped_lock lk{mutex};
    ++callers[caller];
    if (++calls % 2000) {
        return;
    }
    std::vector<std::pair<u64, void*>> top;
    for (const auto& [address, count] : callers) {
        top.emplace_back(count, address);
    }
    std::ranges::sort(top, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) {
        Dl_info info{};
        dladdr(top[i].second, &info);
        std::printf("Recorder sync caller: %llu x %s+0x%lx\n",
                    static_cast<unsigned long long>(top[i].first),
                    info.dli_fname ? info.dli_fname : "?",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(top[i].second) -
                                               reinterpret_cast<uintptr_t>(info.dli_fbase)));
    }
    callers.clear();
}

std::unique_ptr<RecordChunk> Scheduler::AcquireChunk() {
    std::scoped_lock lk{recorder_mutex};
    if (free_chunks.empty()) {
        return std::make_unique<RecordChunk>();
    }
    auto chunk = std::move(free_chunks.back());
    free_chunks.pop_back();
    return chunk;
}

void Scheduler::SignalAfterHostCopies(std::function<void()> signal, bool force_kick) {
    // A direct segment queues it too: signals queued before it must not be overtaken.
    if (!IsRecordingDeferred() && !direct_segment) {
        WaitHostCopies();
        signal();
        return;
    }
    if (CanSignalAfterHostCopiesInline()) [[likely]] {
        signal();
        return;
    }
    BbCopy::FlushBatch();
    if (host_copies_done.load(std::memory_order_acquire) >= host_copies_issued &&
        deferred_signals_done->load(std::memory_order_acquire) >=
            deferred_signals_issued.load(std::memory_order_relaxed)) {
        deferred_signals_issued.fetch_add(1, std::memory_order_relaxed);
        BbCopy::AfterCopies([signal = std::move(signal), done = deferred_signals_done] {
            signal();
            done->fetch_add(1, std::memory_order_release);
        });
        return;
    }
    deferred_signals_issued.fetch_add(1, std::memory_order_relaxed);
    RecordOrdered([signal = std::move(signal), done = deferred_signals_done]() mutable {
        BbCopy::AfterCopies([signal = std::move(signal), done = std::move(done)] {
            signal();
            done->fetch_add(1, std::memory_order_release);
        });
    });
    if (force_kick) {
        KickRecording(true);
    }
}

void Scheduler::WaitPendingFrame() {
    if (const u64 tick = pending_frame_wait_tick.exchange(0, std::memory_order_acq_rel)) {
        BbSections::PauseADecodeScope pause_decode;
        BbStats::WaitTimer timer{BbStats::present_wait_ns};
        Wait(tick);
    }
}

void Scheduler::WaitDeferredSignals() {
    const u64 issued = deferred_signals_issued.load(std::memory_order_relaxed);
    if (deferred_signals_done->load(std::memory_order_acquire) >= issued ||
        BbToggle::Disabled(BbToggle::OrderedGuestWrites)) {
        return;
    }
    BbSections::PauseADecodeScope pause_decode;
    BbStats::WaitTimer timer{BbStats::host_copies_wait_ns};
    KickRecording(true);
    while (deferred_signals_done->load(std::memory_order_acquire) < issued) {
        // Helps the copy threads the signals wait for.
        BbCopy::WaitAsync();
        std::this_thread::yield();
    }
}

namespace {
constexpr u32 HostCopyGranuleShift = 16;
constexpr u64 HostCopyMaxGranules = 64; // larger notes and checks are treated as everywhere
u32 HostCopySlotOf(u64 granule, u32 slots) {
    return u32((granule * 0x9e3779b97f4a7c15ull) >> 40) % slots;
}
} // namespace

void Scheduler::NoteHostCopySource(u64 address, u64 size) {
    if (size == 0) {
        return;
    }
    const std::pair<u64, u64> single{address, size};
    NoteHostCopySources(std::span{&single, 1});
}

void Scheduler::NoteHostCopySources(std::span<const std::pair<u64, u64>> ranges) {
    if (ranges.empty()) {
        return;
    }
    std::scoped_lock lk{host_copy_sources_mutex};
    const u64 seq = ++host_copy_source_seq;
    u64 prev_g = ~0ULL;
    for (const auto& [address, size] : ranges) {
        if (size == 0) {
            continue;
        }
        const u64 first = address >> HostCopyGranuleShift;
        const u64 last = (address + size - 1) >> HostCopyGranuleShift;
        if (last - first >= HostCopyMaxGranules) {
            host_copy_big_seq = seq;
            return;
        }
        for (u64 g = first; g <= last; ++g) {
            if (g == prev_g) {
                continue;
            }
            prev_g = g;
            auto& slot = host_copy_slots[HostCopySlotOf(g, HostCopySlots)];
            if (slot.seq > host_copy_sources_done && slot.granule != g) {
                slot.granule = HostCopyWildcard; // two pending granules share it
            } else if (slot.granule != HostCopyWildcard || slot.seq <= host_copy_sources_done) {
                slot.granule = g;
            }
            slot.seq = seq;
        }
    }
}

void Scheduler::WaitHostCopiesFor(u64 address, u64 size) {
    {
        std::scoped_lock lk{host_copy_sources_mutex};
        bool overlap = host_copy_big_seq > host_copy_sources_done;
        const u64 first = address >> HostCopyGranuleShift;
        const u64 last = (address + std::max<u64>(size, 1) - 1) >> HostCopyGranuleShift;
        if (last - first >= HostCopyMaxGranules) {
            overlap = true;
        }
        for (u64 g = first; !overlap && g <= last; ++g) {
            const auto& slot = host_copy_slots[HostCopySlotOf(g, HostCopySlots)];
            overlap = slot.seq > host_copy_sources_done &&
                      (slot.granule == g || slot.granule == HostCopyWildcard);
        }
        if (!overlap) {
            BbStats::host_copy_waits_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    WaitHostCopies();
}

void Scheduler::WaitHostCopies() {
    u64 sources_seen;
    {
        std::scoped_lock lk{host_copy_sources_mutex};
        sources_seen = host_copy_source_seq;
    }
    // Copies noted after this point may still run when the waits below return.
    struct Forget {
        Scheduler& s;
        u64 seen;
        ~Forget() {
            std::scoped_lock lk{s.host_copy_sources_mutex};
            s.host_copy_sources_done = std::max(s.host_copy_sources_done, seen);
        }
    } forget{*this, sources_seen};
    if (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
        BbStats::WaitTimer timer{BbStats::host_copies_wait_ns};
        BbStats::host_copy_waits.fetch_add(1, std::memory_order_relaxed);
        KickRecording(true);
        while (host_copies_done.load(std::memory_order_acquire) < host_copies_issued) {
            std::this_thread::yield();
        }
    }
    BbStats::WaitTimer timer{BbStats::copy_threads_wait_ns};
    BbCopy::WaitAsync();
}

RecordChunk& Scheduler::CurrentBucketChunk(u32 bucket) {
    auto& b = gbuf_reorder->buckets[bucket];
    if (!b.current) [[unlikely]] {
        b.current = AcquireChunk();
    }
    return *b.current;
}

void Scheduler::RetireBucketChunk(u32 bucket) {
    auto& b = gbuf_reorder->buckets[bucket];
    auto full = AcquireChunk();
    b.current.swap(full);
    if (full && !full->Empty()) {
        b.chunks.push_back(std::move(full));
    }
}

void Scheduler::EnterReorderBucket(u32 bucket) {
    ASSERT(bucket < kNumReorderBuckets);
    if (!gbuf_reorder) [[unlikely]] {
        gbuf_reorder = std::make_unique<GBufReorderState>();
        for (auto& b : gbuf_reorder->buckets) {
            b.dyn_state.Invalidate();
            b.push_state.InvalidateAll();
        }
    }
    auto& b = gbuf_reorder->buckets[bucket];
    if (!b.current) {
        b.current = AcquireChunk();
    }
    active_reorder_bucket = bucket;
    active_dynamic_state = &b.dyn_state;
    reorder_has_draws = true;
    ++gbuf_reorder->stat_draws[bucket];
}

GfxPushStateTracker& Scheduler::ActivePushStateTracker(GfxPushStateTracker& fallback) noexcept {
    if (active_reorder_bucket < kNumReorderBuckets && gbuf_reorder) [[unlikely]] {
        return gbuf_reorder->buckets[active_reorder_bucket].push_state;
    }
    return fallback;
}

void Scheduler::ConsumeReorderStats(std::array<u64, kNumReorderBuckets>& out_draws,
                                    u64& out_flushes) noexcept {
    if (!gbuf_reorder) {
        out_draws.fill(0);
        out_flushes = 0;
        return;
    }
    out_draws = gbuf_reorder->stat_draws;
    out_flushes = gbuf_reorder->stat_flushes;
    gbuf_reorder->stat_draws.fill(0);
    gbuf_reorder->stat_flushes = 0;
}

void Scheduler::FlushReorderBuckets() {
    if (!reorder_has_draws || !gbuf_reorder) {
        return;
    }
    reorder_has_draws = false;
    active_reorder_bucket = kNoReorderBucket;
    active_dynamic_state = &dynamic_state;

    // Preserve strict ordering: everything already in `record_chunk` (e.g. `BeginRendering` +
    // Draw #1) must execute before Bucket 0 (`NearOpaque`).
    if (record_chunk && !record_chunk->Empty()) {
        RetireChunk();
    }

    bool stamped_opaque = false;
    for (u32 idx = 0; idx < kNumReorderBuckets; ++idx) {
        auto& b = gbuf_reorder->buckets[idx];
        const bool has_cur = b.current && !b.current->Empty();
        if (!b.chunks.empty() || has_cur) {
            if (idx < 3u && !stamped_opaque) {
                stamped_opaque = true;
                GpuProfiler::HudOnSubPassChange(this, BbStats::GpuSub_GBuf_WorldAndChr);
                if (record_chunk && !record_chunk->Empty()) {
                    RetireChunk();
                }
            } else if (idx == 3u) {
                GpuProfiler::HudOnSubPassChange(this, BbStats::GpuSub_GBuf_FoliageAndCloth);
                if (record_chunk && !record_chunk->Empty()) {
                    RetireChunk();
                }
            }
            for (auto& chunk : b.chunks) {
                if (chunk && !chunk->Empty()) {
                    segment_bytes += chunk->Size();
                    full_chunks.push_back(std::move(chunk));
                }
            }
            b.chunks.clear();
            if (has_cur) {
                segment_bytes += b.current->Size();
                full_chunks.push_back(std::move(b.current));
            }
        }
        b.dyn_state.Invalidate();
        b.push_state.InvalidateAll();
    }

    dynamic_state.Invalidate();
    BumpDescriptorStateEpoch();
    ++gbuf_reorder->stat_flushes;
}

void Scheduler::KickRecording(bool force) {
    ProducerScope producer{*this, "KickRecording"};
    draws_since_kick = 0;
    if (workers.empty()) {
        return;
    }
    if (reorder_has_draws) {
        if (!force) {
            return;
        }
        FlushReorderBuckets();
    }
    // Callers kick where nobody holds the raw command buffer: deferral resumes.
    if (direct_segment) {
        LeaveDirectSegment();
    }
    direct_mode = false;
    if (!force) {
        MaybeSplit();
    }
    // Batches stream promptly to the active worker with compact 24 B draw closures (48 KiB in
    // Unified mode to cut mutex/futex wakeups by ~3x, 16 KiB in 3-pipeline Stage B).
    if (!force && full_chunks.empty() && CurrentChunk().Size() < kick_threshold_bytes) {
        return;
    }
    HandOver();
}

void Scheduler::MaybeSplit() {
    if (workers.size() < 2 || current_segment + 1 >= MaxSegments || !IsRecordingDeferred() ||
        BbToggle::Disabled(BbToggle::ParallelRecording)) {
        return;
    }
    // Cutting inside a render pass closes and reopens it (forcing G-Buffer store/load and
    // barrier flushes): split only between render passes.
    if (is_rendering) {
        return;
    }
    const size_t bytes = segment_bytes + CurrentChunk().Size();
    if (bytes < split_bytes) {
        return;
    }
    if (is_rendering) {
        if (render_state.secondary_contents == 0u) {
            CarrySuspend(true);
        }
        Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endRendering(); });
        is_rendering = false;
        resume_rendering = true;
    } else {
        CarrySuspend(false);
    }
    if (async_submit) {
        // Its recording thread ends the segment's command buffer (the pool is that thread's).
        Record([](vk::CommandBuffer cmdbuf) { Check(cmdbuf.end()); });
    }
    HandOver();
    ++current_segment;
    batch->segments[current_segment] = vk::CommandBuffer{};
    segment_bytes = 0;
    active_worker.store(current_segment % workers.size(), std::memory_order_relaxed);
    // The next command buffer starts without dynamic state: the next draw sets all of it.
    // Everything else (pipeline, vertex and index buffers, descriptors, push constants) every
    // draw and dispatch records itself.
    dynamic_state.Invalidate();
    BumpDescriptorStateEpoch();
    CarryResume(false);
}

void Scheduler::HandOver() {
    // Entered from inside Record*() on this thread: a fault handler recording mid-command.
    if (const char* inside = producer_scope_where;
        inside && (std::strcmp(inside, "Record") == 0 || std::strcmp(inside, "RecordData") == 0 ||
                   std::strcmp(inside, "RecordOrdered") == 0 ||
                   std::strcmp(inside, "RetireChunk") == 0)) {
        ReportProducer("REENTERED recording", u32(gettid()), inside, "HandOver");
    }
    ProducerScope producer{*this, "HandOver"};
    if (!record_chunk || !ordered_chunk) {
        // Left behind by another HandOver interrupted between handing a chunk over and
        // taking a new one (see ProducerScope). Recover instead of dereferencing null.
        ReportProducer("HandOver without a current chunk", producer_tid.load(), "?", "HandOver");
        if (!record_chunk) {
            record_chunk = AcquireChunk();
        }
        if (!ordered_chunk) {
            ordered_chunk = AcquireChunk();
        }
    }
    const bool commands = !full_chunks.empty() || !record_chunk->Empty();
    const bool ordered = !ordered_full.empty() || !ordered_chunk->Empty();
    if (!commands && !ordered) {
        return;
    }
    const bool need_next_record = !record_chunk->Empty();
    const bool need_next_ordered = !ordered_chunk->Empty();
    Worker& worker = *workers[current_segment % workers.size()];
    bool wake = false;
    {
        // S5-1: Merge free_chunks pop + queue handoff under ONE `recorder_mutex` lock (cuts
        // 2-3 locks/HandOver to 1 while keeping `record_chunk`/`ordered_chunk` always non-null).
        std::unique_ptr<RecordChunk> next_record;
        std::unique_ptr<RecordChunk> next_ordered;
        std::unique_lock lk{recorder_mutex};
        if (need_next_record && !free_chunks.empty()) {
            next_record = std::move(free_chunks.back());
            free_chunks.pop_back();
        }
        if (need_next_ordered && !free_chunks.empty()) {
            next_ordered = std::move(free_chunks.back());
            free_chunks.pop_back();
        }
        if ((need_next_record && !next_record) || (need_next_ordered && !next_ordered)) [[unlikely]] {
            lk.unlock();
            if (need_next_record && !next_record) {
                next_record = std::make_unique<RecordChunk>();
            }
            if (need_next_ordered && !next_ordered) {
                next_ordered = std::make_unique<RecordChunk>();
            }
            lk.lock();
        }
        if (commands) {
            for (auto& chunk : full_chunks) {
                chunk->segment = current_segment;
                chunk->batch = batch;
                worker.queue.push_back(std::move(chunk));
                ++batch->handed[current_segment];
            }
            if (next_record) {
                record_chunk.swap(next_record); // next_record: the chunk handed over
                segment_bytes += next_record->Size();
                next_record->segment = current_segment;
                next_record->batch = batch;
                worker.queue.push_back(std::move(next_record));
                ++batch->handed[current_segment];
            }
            worker.queued.store(worker.queue.size(), std::memory_order_release);
            wake = worker.sleeping;
        }
        if (ordered) {
            // They run after the commands handed over with them (recorded before or among them).
            const auto queue = [&](std::unique_ptr<RecordChunk> chunk) {
                chunk->segment = current_segment;
                chunk->batch = batch;
                chunk->after = batch->handed[current_segment];
                ordered_queue.push_back(std::move(chunk));
            };
            for (auto& chunk : ordered_full) {
                queue(std::move(chunk));
            }
            if (next_ordered) {
                ordered_chunk.swap(next_ordered); // next_ordered: the chunk handed over
                queue(std::move(next_ordered));
            }
            ordered_queued.store(ordered_queue.size(), std::memory_order_release);
            // Any thread may run them; the current segment's thread is woken for them (when it
            // sleeps): it spins for work anyway, and waking another thread per small copy cost
            // a few percent of the frame rate on 4 cores / 8 threads. A thread that is awake
            // picks them up by itself.
            if (!ordered_running) {
                wake |= worker.sleeping;
            }
        }
    }
    full_chunks.clear();
    ordered_full.clear();
    // A busy thread picks the new chunks up by itself: waking it is a syscall per draw.
    if (wake) {
        worker.cv.notify_one();
    }
}

bool Scheduler::RecordingIdle() const {
    if (!ordered_queue.empty() || ordered_running) {
        return false;
    }
    for (const auto& worker : workers) {
        if (!worker->queue.empty() || worker->busy) {
            return false;
        }
    }
    return true;
}

bool Scheduler::OrderedReady() const {
    if (ordered_queue.empty() || ordered_running) {
        return false;
    }
    const RecordChunk& next = *ordered_queue.front();
    for (u32 i = 0; i < next.segment; ++i) {
        if (next.batch->recorded[i] != next.batch->handed[i]) {
            return false;
        }
    }
    return next.batch->recorded[next.segment] >= next.after;
}

void Scheduler::SyncRecording() {
    if (workers.empty()) {
        return;
    }
    KickRecording(true);
    BbSections::PauseADecodeScope pause_decode;
    BbStats::WaitTimer timer{BbStats::sync_recording_ns};
    std::unique_lock lk{recorder_mutex};
    if (!RecordingIdle()) {
        ++recorder_idle_waiters;
        recorder_idle_cv.wait(lk, [this] { return RecordingIdle(); });
        --recorder_idle_waiters;
    }
}

void Scheduler::EnterDirectMode() {
    if (reorder_has_draws) [[unlikely]] {
        FlushReorderBuckets();
    }
    // With submissions going out from the recording threads, the commands recorded
    // here get a segment of their own, from this thread's pool, after the segments handed over:
    // the recording threads go on with those instead of this thread waiting for them (~90 us,
    // the upscaler's passes every frame). BB_DIRECT_SEGMENT=0: the wait.
    static const bool own_segment = [] {
        const char* env = std::getenv("BB_DIRECT_SEGMENT");
        return !(env && env[0] == '0');
    }();
    if (own_segment && async_submit && current_segment + 2 < MaxSegments &&
        !BbToggle::Disabled(BbToggle::ThreadedRecording)) {
        if (is_rendering) {
            if (render_state.secondary_contents == 0u) {
                CarrySuspend(true);
            }
            Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endRendering(); });
            is_rendering = false;
            resume_rendering = true;
        } else {
            CarrySuspend(false);
        }
        // A segment nothing was handed to yet is not begun: it becomes the direct one.
        const bool untouched =
            batch->handed[current_segment] == 0 && full_chunks.empty() && CurrentChunk().Empty();
        if (!untouched) {
            // Its recording thread ends the segment's command buffer (the pool is that thread's).
            Record([](vk::CommandBuffer cmdbuf) { Check(cmdbuf.end()); });
            HandOver();
            ++current_segment;
        }
        if (!direct_pool) {
            direct_pool = std::make_unique<CommandPool>(instance, &work_semaphore);
        }
        current_cmdbuf = BeginCommandBuffer(*direct_pool);
        batch->segments[current_segment] = current_cmdbuf;
        segment_bytes = 0;
        direct_mode = true;
        direct_segment = true;
        dynamic_state.Invalidate();
        BumpDescriptorStateEpoch();
        CarryResume(false);
        return;
    }
    SyncRecording();
    direct_mode = true;
    BumpDescriptorStateEpoch();
    // The recording threads are idle: this thread may use the segment's command pool.
    auto& cmdbuf = batch->segments[current_segment];
    if (!cmdbuf) {
        cmdbuf = BeginCommandBuffer(*workers[current_segment % workers.size()]->pool);
    }
    current_cmdbuf = cmdbuf;
}

void Scheduler::LeaveDirectSegment() {
    if (is_rendering) {
        if (render_state.secondary_contents == 0u) {
            CarrySuspend(true);
        }
        current_cmdbuf.endRendering();
        is_rendering = false;
        resume_rendering = true;
    } else {
        CarrySuspend(false);
    }
    Check(current_cmdbuf.end());
    current_cmdbuf = vk::CommandBuffer{};
    direct_mode = false;
    direct_segment = false;
    ++current_segment;
    batch->segments[current_segment] = vk::CommandBuffer{};
    segment_bytes = 0;
    active_worker.store(current_segment % workers.size(), std::memory_order_relaxed);
    dynamic_state.Invalidate();
    BumpDescriptorStateEpoch();
    CarryResume(false);
}

void Scheduler::RecorderThread(std::stop_token stoken, u32 index) {
    BbThreads::gpu_side_helper = true; // the submissions go out from here (ordered tasks)
    if (index == 0) {
        Common::SetCurrentThreadName("bb:VkRecorder");
        BbThreads::PinToVkRecorderCore(); // dedicated physical core in CCD1 sharing L3 with bb:GpuComm
    } else {
        char name[16];
        std::snprintf(name, sizeof(name), "bb:VkRecorder%u", index);
        Common::SetCurrentThreadName(name);
        BbThreads::PinToGpuDomain(); // with the draw recording thread whose chunks it records
    }
    Worker& worker = *workers[index];
    std::vector<std::unique_ptr<RecordChunk>> ordered;
    std::vector<std::unique_ptr<RecordChunk>> local_chunks;
    local_chunks.reserve(8);
    const auto has_work = [&] {
        return !worker.queue.empty() || OrderedReady();
    };
    while (true) {
        // The thread of the segment being recorded spins briefly before sleeping: its next
        // chunk usually follows within microseconds, and a sleeping thread costs the producer
        // a wake-up syscall per kick. Keep the default tight (20 us) so inter-chunk and
        // inter-frame gaps do not burn ~1.6 ms/frame of empty PAUSE loops on bb:VkRecorder.
        if (active_worker.load(std::memory_order_relaxed) == index &&
            worker.queued.load(std::memory_order_acquire) == 0 &&
            ordered_queued.load(std::memory_order_acquire) == 0) {
            static const auto spin_time = std::chrono::microseconds([] {
                if (const char* env = std::getenv("BB_RECORDER_SPIN_US")) {
                    return std::max(0, std::atoi(env));
                }
                return BbThreads::Available() <= 8u ? 2 : 16;
            }());
            if (spin_time.count() > 0) {
                const auto spin_until = std::chrono::steady_clock::now() + spin_time;
                for (u32 spins = 1; worker.queued.load(std::memory_order_acquire) == 0 &&
                                    ordered_queued.load(std::memory_order_acquire) == 0;
                     ++spins) {
                    __builtin_ia32_pause();
                    // The clock is read every 256 pauses, not per iteration.
                    if (!(spins & 255) &&
                        (stoken.stop_requested() || std::chrono::steady_clock::now() >= spin_until)) {
                        break;
                    }
                }
            }
        }
        {
            std::unique_lock lk{recorder_mutex};
            if (!has_work()) {
                worker.sleeping = true;
                worker.cv.wait(lk, stoken, has_work);
                worker.sleeping = false;
                if (!has_work()) {
                    return; // stop requested
                }
            }
            if (OrderedReady()) {
                // Every chunk whose commands are recorded, in order.
                do {
                    ordered.push_back(std::move(ordered_queue.front()));
                    ordered_queue.pop_front();
                } while (OrderedReady());
                ordered_running = true;
                ordered_queued.store(ordered_queue.size(), std::memory_order_release);
            } else {
                auto* const first_batch = worker.queue.front()->batch;
                const u32 first_seg = worker.queue.front()->segment;
                const u32 max_before_ordered =
                    (!ordered_queue.empty() &&
                     ordered_queue.front()->batch == first_batch &&
                     ordered_queue.front()->segment == first_seg &&
                     ordered_queue.front()->after > first_batch->recorded[first_seg])
                        ? (ordered_queue.front()->after - first_batch->recorded[first_seg])
                        : 8u;
                const u32 take_limit = std::clamp<u32>(max_before_ordered, 1u, 8u);
                do {
                    local_chunks.push_back(std::move(worker.queue.front()));
                    worker.queue.pop_front();
                } while (local_chunks.size() < take_limit && !worker.queue.empty() &&
                         worker.queue.front()->batch == first_batch &&
                         worker.queue.front()->segment == first_seg);
                worker.queued.store(worker.queue.size(), std::memory_order_release);
                worker.busy = true;
            }
        }
        if (!ordered.empty()) {
            for (auto& task : ordered) {
                task->Execute({});
            }
            std::scoped_lock lk{recorder_mutex};
            for (auto& task : ordered) {
                free_chunks.push_back(std::move(task));
            }
            ordered.clear();
            ordered_running = false;
            if (recorder_idle_waiters != 0u) [[unlikely]] {
                recorder_idle_cv.notify_all();
            }
            continue;
        }
        // The segment's command buffer is begun by the first chunk; it is ended at the
        // submission, after SyncRecording(). Only this thread uses the pool meanwhile.
        auto& cmdbuf = local_chunks[0]->batch->segments[local_chunks[0]->segment];
        if (!cmdbuf) {
            cmdbuf = BeginCommandBuffer(*worker.pool);
        }
        for (auto& c : local_chunks) {
            c->Execute(cmdbuf);
        }
        {
            std::scoped_lock lk{recorder_mutex};
            auto& first = local_chunks[0];
            first->batch->recorded[first->segment] += static_cast<u32>(local_chunks.size());
            for (auto& c : local_chunks) {
                free_chunks.push_back(std::move(c));
            }
            local_chunks.clear();
            worker.busy = false;
            if (recorder_idle_waiters != 0u && (worker.queue.empty() || OrderedReady())) [[unlikely]] {
                recorder_idle_cv.notify_all();
            }
        }
    }
}

void Scheduler::Flush(SubmitInfo& info) {
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish() {
    const u64 tick = CurrentTick();
    Flush();
    Wait(tick);
}

void Scheduler::Wait(u64 tick) {
    if (tick >= CurrentTick()) {
        Flush(); // the tick is the one being recorded: nothing would ever signal it
    }
    BbSections::PauseADecodeScope pause_decode;
    BbWaitTrace::Scope trace;
    BbStats::WaitTimer timer{BbStats::tick_wait_ns};
    work_semaphore.Wait(tick);
}

void Scheduler::PopPendingOperations() {
    if (num_pending_ops.load(std::memory_order_acquire) == 0) {
        return; // every draw comes here
    }
    std::scoped_lock lk{pending_ops_mutex};
    if (pending_ops.empty()) {
        return;
    }
    // Asking the driver is an ioctl: when the oldest operation is not free yet, only every
    // 32nd call asks (~0.3 ms apart at the draw rate).
    if (!work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        if ((++pending_polls & 31) != 0 && !BbToggle::Disabled(BbToggle::PendingPollLimit)) {
            return;
        }
        work_semaphore.Refresh();
    }
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        auto op = std::move(pending_ops.front());
        pending_ops.pop_front();
        num_pending_ops.fetch_sub(1, std::memory_order_release);
        op.callback();
    }
}

SubmissionBatch* Scheduler::AcquireBatch() {
    std::scoped_lock lk{recorder_mutex};
    SubmissionBatch* next;
    if (free_batches.empty()) {
        next = all_batches.emplace_back(std::make_unique<SubmissionBatch>()).get();
    } else {
        next = free_batches.back();
        free_batches.pop_back();
    }
    next->Reset();
    return next;
}

void Scheduler::AllocateWorkerCommandBuffers() {
    if (async_submit) {
        // BB_ASYNC_SUBMIT: the earlier submissions may still be recorded (and their pools
        // used) on the recording threads: segment 0 is begun there too, on its first chunk,
        // or by EnterDirectMode once they are idle.
        batch = AcquireBatch();
        current_cmdbuf = vk::CommandBuffer{};
        direct_mode = false;
    } else {
        const vk::CommandBufferBeginInfo begin_info = {
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        };
        current_cmdbuf = command_pool.Commit();
        Check(current_cmdbuf.begin(begin_info));
        if (DynCheck::Enabled()) {
            DynCheck::Begin(current_cmdbuf);
        }
        // The first segment (worker 0, whose pool this is) of the next submission.
        if (!batch) {
            batch = AcquireBatch();
        }
        batch->Reset();
        batch->segments[0] = current_cmdbuf;
    }
    current_segment = 0;
    segment_bytes = 0;
    active_worker.store(0, std::memory_order_relaxed);

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();
    BumpDescriptorStateEpoch();

}

void Scheduler::QueueSubmit(std::span<const vk::CommandBuffer> cmdbufs, SubmitInfo& info) {
    const vk::TimelineSemaphoreSubmitInfo timeline{
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    const vk::LatencySubmissionPresentIdNV latency_present_id{
        .pNext = &timeline,
        .presentID = info.present_id,
    };
#endif
    const void* submit_pnext = &timeline;
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
    if (instance.IsLowLatency2Supported() && info.present_id != 0) {
        submit_pnext = &latency_present_id;
    }
#endif
    const vk::SubmitInfo submit{
        .pNext = submit_pnext,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = info.wait_stages.data(),
        .commandBufferCount = u32(cmdbufs.size()),
        .pCommandBuffers = cmdbufs.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };
    for (auto& operation : info.before_submit) {
        operation();
    }
    const bool mark_ll_render = info.mark_render_submit && info.present_id != 0;
    if (mark_ll_render) {
        LowLatency::MarkRenderSubmitStart(info.present_id);
    }
    const vk::Result result = submit_queue.submit(submit, info.fence);
    if (mark_ll_render) {
        LowLatency::MarkRenderSubmitEnd(info.present_id);
    }
    if (result == vk::Result::eErrorDeviceLost) {
        Breadcrumbs::ReportDeviceLost("submit");
    }
    Check<"submit commands">(result);
    for (auto& operation : info.after_submit) {
        operation();
    }
    recorded_segments.fetch_add(cmdbufs.size(), std::memory_order_relaxed);
    recorded_submissions.fetch_add(1, std::memory_order_relaxed);
}

void Scheduler::OpenSubmissionProfile() {
    if (submission_profile_open) {
        return;
    }
    submission_profile_open = true;
    GpuProfiler::HudBeginSubmission(this);
    if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
        profiler->Mark(0x5B318ull, [] {
            return std::string{"(submission start: copies and barriers before its first mark)"};
        });
    }
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    ProducerScope producer{*this, "SubmitExecution"};
    for (u32 i = 0; i < num_next_submit_waits; ++i) {
        info.AddWait(next_submit_waits[i].semaphore, next_submit_waits[i].tick,
                     next_submit_waits[i].stage);
    }
    num_next_submit_waits = 0;
    if (async_submit) {
        SubmitAsync(info);
        return;
    }
    if (const u64 req_present_seq = present_order_gate.RequiredSeq(); req_present_seq != 0) {
        present_order_gate.WaitUntilSubmitted(
            req_present_seq, BbStats::loading_burst.load(std::memory_order_relaxed));
    }
    std::unique_lock<std::mutex> lk;
    if (!uses_dedicated_present_queue) {
        lk = std::unique_lock<std::mutex>{submit_mutex};
    }
    const u64 tick = work_semaphore.NextTick();
    if (on_submit) {
        on_submit(info);
    }
    EndRendering();
    CarrySuspend(false);
    const bool is_frame_end = std::exchange(frame_end_submission, false);
    if (submission_profile_open) {
        GpuProfiler::HudEndSubmission(this, tick, is_frame_end);
        if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
            if (is_frame_end) {
                submission_in_frame = 0;
                profiler->Mark(0x5B319ull, [] {
                    return std::string{"(after a frame's last submission: presenter, GPU idle)"};
                });
            } else {
                // Numbered within the frame: which of the frame's submissions the GPU waits after.
                const u32 n = std::min(submission_in_frame++, 15u);
                profiler->Mark(0x5B320ull + n, [n] {
                    return fmt::format("(between submissions: GPU idle, after submission {})", n);
                });
            }
        }
        submission_profile_open = false;
    } else {
        GpuProfiler::HudEndSubmission(this, tick, is_frame_end);
        if (is_frame_end) {
            submission_in_frame = 0;
        }
    }
    SyncRecording();
    // Guest memory copies into staging this submission reads (copy threads).
    WaitHostCopies();
    resume_rendering = false;
    // The segments' command buffers in stream order (the recording threads are idle).
    std::array<vk::CommandBuffer, MaxSegments> cmdbufs;
    u32 count = 0;
    if (workers.empty()) {
        cmdbufs[count++] = current_cmdbuf;
    } else {
        for (u32 i = 0; i <= current_segment; ++i) {
            if (batch->segments[i]) {
                cmdbufs[count++] = batch->segments[i];
            }
        }
    }
    for (u32 i = 0; i < count; ++i) {
        Check(cmdbufs[i].end());
    }
    info.AddSignal(work_semaphore.Handle(), tick);
    QueueSubmit({cmdbufs.data(), count}, info);
    submitted_tick.store(tick, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (submitted_waiters.load(std::memory_order_relaxed) != 0u) [[unlikely]] {
        Common::AtomicNotifyAll(submitted_tick);
    }
    // No semaphore query here (an ioctl per submission): PopPendingOperations asks when an
    // operation waits, the GPU signal thread on every fence.
    AllocateWorkerCommandBuffers();
    CarryResume(false);
    PopPendingOperations();
}

void Scheduler::SubmitAsync(SubmitInfo& info) {
    const u64 tick = work_semaphore.NextTick();
    if (on_submit) {
        on_submit(info);
    }
    EndRendering();
    CarrySuspend(false);
    const bool is_frame_end = std::exchange(frame_end_submission, false);
    if (submission_profile_open) {
        GpuProfiler::HudEndSubmission(this, tick, is_frame_end);
        if (auto* profiler = GpuProfiler::Get(); profiler && profiler->Records(this)) {
            if (is_frame_end) {
                submission_in_frame = 0;
                profiler->Mark(0x5B319ull, [] {
                    return std::string{"(after a frame's last submission: presenter, GPU idle)"};
                });
            } else {
                // Numbered within the frame: which of the frame's submissions the GPU waits after.
                const u32 n = std::min(submission_in_frame++, 15u);
                profiler->Mark(0x5B320ull + n, [n] {
                    return fmt::format("(between submissions: GPU idle, after submission {})", n);
                });
            }
        }
        submission_profile_open = false;
    } else {
        GpuProfiler::HudEndSubmission(this, tick, is_frame_end);
        if (is_frame_end) {
            submission_in_frame = 0;
        }
    }
    resume_rendering = false;
    // Every segment's command buffer is ended by its recording thread (the pool is its own);
    // MaybeSplit ended the earlier ones. A direct segment is this thread's.
    if (direct_segment) {
        Check(current_cmdbuf.end());
        current_cmdbuf = vk::CommandBuffer{};
        direct_mode = false;
        direct_segment = false;
    } else {
        submission_profile_open = true;
        Record([](vk::CommandBuffer cmdbuf) { Check(cmdbuf.end()); });
        submission_profile_open = false;
    }
    // Guest memory copies into staging this submission reads: on the copy threads by then.
    BbCopy::FlushBatch();
    info.AddSignal(work_semaphore.Handle(), tick);
    // Goes out once the commands handed over before it are recorded (an ordered task: in order
    // with the other submissions and after the copies and signals queued before it).
    const u64 req_present_seq = present_order_gate.RequiredSeq();
    RecordOrdered(
        [this, submitted = batch, info = std::move(info), tick, req_present_seq]() mutable {
            BbCopy::WaitAsync();
            std::array<vk::CommandBuffer, MaxSegments> cmdbufs{};
            u32 count = 0;
            for (const auto cmdbuf : submitted->segments) {
                if (cmdbuf) {
                    cmdbufs[count++] = cmdbuf;
                }
            }
            const bool bypass = BbStats::loading_burst.load(std::memory_order_relaxed);
            const bool gate_ready =
                (req_present_seq == 0) || present_order_gate.IsSatisfied(req_present_seq, bypass);
            bool run_inline = false;
            {
                std::scoped_lock lk{pending_submits_mutex};
                if (pending_submits.empty() && !pending_submits_busy && gate_ready) {
                    // Fast path: no prior gated submits pending and gate is already open — submit
                    // inline on `bb:VkRecorder` with zero wakeup / thread hop (ordered_running=true
                    // guarantees no concurrent ordered producer can enqueue behind us).
                    run_inline = true;
                } else {
                    // Gate is still closed (e.g. Windows AMD uncapped post-KHR hold) or an earlier
                    // batch is still queued: hand the already-recorded command buffers off to
                    // `bb:VkSubmit` so `bb:VkRecorder` never stalls mid-frame recording Subm #2/#3.
                    pending_submits.push_back(PendingSubmit{
                        .submitted = submitted,
                        .cmdbufs = cmdbufs,
                        .count = count,
                        .info = std::move(info),
                        .tick = tick,
                        .req_present_seq = req_present_seq,
                    });
                    if (!pending_submits_thread.joinable()) {
                        pending_submits_thread =
                            std::jthread(std::bind_front(&Scheduler::AsyncSubmitThread, this));
                    }
                    pending_submits_cv.notify_one();
                }
            }
            if (run_inline) {
                ExecutePreparedSubmit(submitted, {cmdbufs.data(), count}, info, tick);
            }
        });
    KickRecording(true);
    AllocateWorkerCommandBuffers();
    CarryResume(false);
    PopPendingOperations();
}

void Scheduler::ExecutePreparedSubmit(SubmissionBatch* submitted,
                                      std::span<const vk::CommandBuffer> cmdbufs, SubmitInfo& info,
                                      u64 tick) {
    const std::array<SubmissionBatch*, 1> single{submitted};
    ExecutePreparedSubmits(single, cmdbufs, info, tick);
}

void Scheduler::ExecutePreparedSubmits(std::span<SubmissionBatch* const> submitted_batches,
                                       std::span<const vk::CommandBuffer> cmdbufs, SubmitInfo& info,
                                       u64 tick) {
    {
        std::unique_lock<std::mutex> lk;
        if (!uses_dedicated_present_queue) {
            lk = std::unique_lock<std::mutex>{submit_mutex};
        }
        QueueSubmit(cmdbufs, info);
    }
    BbTimeline::Note(BbTimeline::VulkanSubmit, tick, 2); // the actual vkQueueSubmit
    submitted_tick.store(tick, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (submitted_waiters.load(std::memory_order_relaxed) != 0u) [[unlikely]] {
        Common::AtomicNotifyAll(submitted_tick);
    }
    std::scoped_lock lk{recorder_mutex};
    for (SubmissionBatch* sb : submitted_batches) {
        free_batches.push_back(sb);
    }
}

void Scheduler::AsyncSubmitThread(std::stop_token stoken) {
    BbThreads::gpu_side_helper = true;
    Common::SetCurrentThreadName("bb:VkSubmit");
    static const bool submit_merge_enabled = [] {
        const char* env = std::getenv("BB_SUBMIT_MERGE");
        return !env || env[0] != '0';
    }();
    constexpr size_t MaxMergedSubmits = 8;
    constexpr size_t MaxMergedCmdBufs = 32;
    const vk::Semaphore ws_handle = work_semaphore.Handle();
    const auto can_merge_tail = [&](const SubmitInfo& info) {
        return !info.fence && info.after_submit.empty() && !info.mark_render_submit &&
               info.num_signal_semas == 1 && info.signal_semas[0] == ws_handle;
    };
    while (true) {
        PendingSubmit first{};
        {
            std::unique_lock lk{pending_submits_mutex};
            pending_submits_cv.wait(lk, stoken, [this] { return !pending_submits.empty(); });
            if (pending_submits.empty()) {
                return; // stop requested and queue empty
            }
            first = std::move(pending_submits.front());
            pending_submits.pop_front();
            pending_submits_busy = true;
        }
        if (first.req_present_seq != 0) {
            present_order_gate.WaitUntilSubmitted(
                first.req_present_seq, BbStats::loading_burst.load(std::memory_order_relaxed));
        }

        // B3 (SubmitMerge): once the head's present gate is satisfied, coalesce any consecutive
        // queued PendingSubmits that carry no intermediate fence/wait/sparse/Reflex boundary into
        // one vkQueueSubmit (amortizing WDDM / RADV submission ioctl overhead).
        std::array<SubmissionBatch*, MaxMergedSubmits> batches{};
        std::array<vk::CommandBuffer, MaxMergedCmdBufs> cmdbufs{};
        size_t batch_count = 0;
        size_t cmdbuf_count = 0;
        batches[batch_count++] = first.submitted;
        for (u32 i = 0; i < first.count; ++i) {
            cmdbufs[cmdbuf_count++] = first.cmdbufs[i];
        }
        SubmitInfo merged_info = std::move(first.info);
        u64 merged_tick = first.tick;
        u64 merged_gate_seq = first.req_present_seq;

        if (submit_merge_enabled && can_merge_tail(merged_info)) {
            const bool bypass = BbStats::loading_burst.load(std::memory_order_relaxed);
            std::scoped_lock lk{pending_submits_mutex};
            while (!pending_submits.empty() && batch_count < MaxMergedSubmits) {
                const PendingSubmit& next = pending_submits.front();
                if (cmdbuf_count + next.count > MaxMergedCmdBufs ||
                    !next.info.before_submit.empty() || next.info.num_wait_semas != 0 ||
                    next.info.mark_render_submit ||
                    (merged_info.present_id != 0 && next.info.present_id != 0 &&
                     merged_info.present_id != next.info.present_id)) {
                    break;
                }
                const bool next_gate_ok =
                    (next.req_present_seq == 0) || (next.req_present_seq <= merged_gate_seq) ||
                    present_order_gate.IsSatisfied(next.req_present_seq, bypass);
                if (!next_gate_ok) {
                    break;
                }
                PendingSubmit taken = std::move(pending_submits.front());
                pending_submits.pop_front();
                batches[batch_count++] = taken.submitted;
                for (u32 i = 0; i < taken.count; ++i) {
                    cmdbufs[cmdbuf_count++] = taken.cmdbufs[i];
                }
                // `merged_info` previously only signaled `work_semaphore(old_tick)`, so adopting
                // `taken.info`'s signal list, fence, and after_submit satisfies every earlier tick.
                merged_info.signal_semas = taken.info.signal_semas;
                merged_info.signal_ticks = taken.info.signal_ticks;
                merged_info.num_signal_semas = taken.info.num_signal_semas;
                merged_info.fence = taken.info.fence;
                merged_info.after_submit = std::move(taken.info.after_submit);
                if (merged_info.present_id == 0) {
                    merged_info.present_id = taken.info.present_id;
                }
                merged_tick = taken.tick;
                if (taken.req_present_seq > merged_gate_seq) {
                    merged_gate_seq = taken.req_present_seq;
                }
                if (!can_merge_tail(merged_info)) {
                    break;
                }
            }
        }

        ExecutePreparedSubmits({batches.data(), batch_count}, {cmdbufs.data(), cmdbuf_count},
                               merged_info, merged_tick);
        {
            std::scoped_lock lk{pending_submits_mutex};
            pending_submits_busy = false;
            if (merged_gate_seq > pending_submits_last_gate_seq) {
                pending_submits_last_gate_seq = merged_gate_seq;
            }
            pending_submits_idle_cv.notify_all();
        }
    }
}

void Scheduler::YieldForGatedPendingSubmits(u64 released_seq, u32 max_wait_us) noexcept {
    if (released_seq == 0) {
        return;
    }
    std::unique_lock lk{pending_submits_mutex};
    const auto dispatched = [&] {
        if (pending_submits_last_gate_seq >= released_seq) {
            return true;
        }
        if (!pending_submits_busy &&
            (pending_submits.empty() || pending_submits.front().req_present_seq > released_seq)) {
            return true;
        }
        return false;
    };
    if (dispatched()) {
        return;
    }
    pending_submits_idle_cv.wait_for(lk, std::chrono::microseconds(max_wait_us), dispatched);
}

void Scheduler::DrainPendingSubmits() {
    std::unique_lock lk{pending_submits_mutex};
    pending_submits_idle_cv.wait(lk,
                                 [this] { return pending_submits.empty() && !pending_submits_busy; });
}

void Scheduler::PriorityOpsThread(std::stop_token stop) {
    Common::SetCurrentThreadName("bb:SchedOps");
    while (true) {
        PendingOp op;
        {
            std::unique_lock lk{priority_ops_mutex};
            if (!priority_ops_cv.wait(lk, stop, [this] { return !priority_ops.empty(); })) {
                return;
            }
            op = std::move(priority_ops.front());
            priority_ops.pop_front();
        }
        work_semaphore.Wait(op.gpu_tick);
        if (stop.stop_requested()) {
            return;
        }
        op.callback();
    }
}

} // namespace Vulkan

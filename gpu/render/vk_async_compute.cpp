// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_async_compute.h"

#include <array>

#include "common/assert.h"
#include "render/scheduler.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"

namespace Vulkan {

namespace {
constexpr u32 kGrowBy = 4;
}

AsyncComputeQueue::AsyncComputeQueue(const Instance& instance_)
    : instance{instance_}, device{instance_.GetDevice()}, queue{instance_.GetAsyncComputeQueue()},
      queue_family{instance_.GetAsyncComputeQueueFamilyIndex()},
      shared_queue_mutex{instance_.IsAsyncComputeSharedWithReadback()
                             ? &instance_.GetSharedComputeQueueMutex()
                             : nullptr},
      timeline{instance_} {
    if (!queue || queue_family == Instance::NoFamily ||
        queue_family == instance.GetGraphicsQueueFamilyIndex()) {
        return;
    }

    auto [res, created] = device.createCommandPoolUnique({
        .flags = vk::CommandPoolCreateFlagBits::eTransient |
                 vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
        .queueFamilyIndex = queue_family,
    });
    if (res != vk::Result::eSuccess) {
        return;
    }
    pool = std::move(created);
    SetObjectName(device, *pool, "AsyncComputePool");

    const auto families = instance.GetPhysicalDevice().getQueueFamilyProperties();
    const bool has_ts = queue_family < families.size() && families[queue_family].timestampValidBits > 0;
    if (has_ts) {
        auto [qres, qpool] = device.createQueryPoolUnique({
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = kMaxTsPairs * 2u,
        });
        if (qres == vk::Result::eSuccess) {
            ts_pool = std::move(qpool);
            device.resetQueryPool(*ts_pool, 0u, kMaxTsPairs * 2u);
            ts_period_ns = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
            SetObjectName(device, *ts_pool, "AsyncComputeTimestamps");
        }
    }

    available = true;
}

AsyncComputeQueue::~AsyncComputeQueue() {
    if (!available) {
        return;
    }
    const u64 sub = submitted_tick.load(std::memory_order_acquire);
    if (sub > 0) {
        timeline.Wait(sub);
    }
}

void AsyncComputeQueue::CollectCompletedTimestamps() {
    if (!ts_pool) {
        return;
    }
    const u64 done = timeline.KnownGpuTick();
    for (u32 p = 0; p < kMaxTsPairs; ++p) {
        if (!ts_pair_pending[p] || ts_pair_ticks[p] > done) {
            continue;
        }
        std::array<u64, 2> stamps{};
        const auto res = device.getQueryPoolResults(
            *ts_pool, p * 2u, 2u, sizeof(stamps), stamps.data(), sizeof(u64),
            vk::QueryResultFlagBits::e64);
        if (res == vk::Result::eSuccess && stamps[1] > stamps[0]) {
            const double dt_ns = double(stamps[1] - stamps[0]) * double(ts_period_ns);
            if (dt_ns > 0.0 && dt_ns < 1e8) {
                BbStats::async_compute_busy_ns.fetch_add(static_cast<u64>(dt_ns),
                                                         std::memory_order_relaxed);
            }
        }
        device.resetQueryPool(*ts_pool, p * 2u, 2u);
        ts_pair_pending[p] = false;
    }
}

vk::CommandBuffer AsyncComputeQueue::AcquireCmdBuf(u64 async_tick, u32& out_ts_slot) {
    out_ts_slot = 0xFFFFFFFFu;
    if (ts_pool) {
        CollectCompletedTimestamps();
        const u64 done = timeline.KnownGpuTick();
        for (u32 step = 0; step < kMaxTsPairs; ++step) {
            const u32 p = (next_ts_pair + step) % kMaxTsPairs;
            if (!ts_pair_pending[p] || ts_pair_ticks[p] <= done) {
                if (ts_pair_pending[p]) {
                    device.resetQueryPool(*ts_pool, p * 2u, 2u);
                    ts_pair_pending[p] = false;
                }
                out_ts_slot = p;
                next_ts_pair = (p + 1u) % kMaxTsPairs;
                break;
            }
        }
    }

    const auto take = [&](size_t idx) {
        entries[idx].tick = async_tick;
        entries[idx].ts_slot = out_ts_slot;
        next_entry = (idx + 1u) % entries.size();
        return entries[idx].buffer;
    };

    for (int attempt = 0; attempt < 2 && !entries.empty(); ++attempt) {
        if (attempt == 1) {
            timeline.Refresh();
            CollectCompletedTimestamps();
        }
        const u64 done = timeline.KnownGpuTick();
        for (size_t i = next_entry; i < entries.size(); ++i) {
            if (entries[i].tick <= done) {
                return take(i);
            }
        }
    }
    const u64 done = timeline.KnownGpuTick();
    for (size_t i = 0; i < next_entry && i < entries.size(); ++i) {
        if (entries[i].tick <= done) {
            return take(i);
        }
    }

    const size_t first_new = entries.size();
    std::array<vk::CommandBuffer, kGrowBy> bufs{};
    const vk::CommandBufferAllocateInfo alloc{
        .commandPool = *pool,
        .level = vk::CommandBufferLevel::ePrimary,
        .commandBufferCount = kGrowBy,
    };
    Check<"alloc async compute cmdbufs">(device.allocateCommandBuffers(&alloc, bufs.data()));
    for (const vk::CommandBuffer b : bufs) {
        SetObjectName(device, b, "AsyncComputeCmdBuf {}", entries.size());
        entries.push_back({b, 0u, 0xFFFFFFFFu});
    }
    return take(first_new);
}

void AsyncComputeQueue::ExecuteOnComputeQueue(
    vk::Semaphore gfx_sem, u64 gfx_tick, vk::PipelineStageFlags2 wait_gfx_stage, u64 async_tick,
    const std::function<void(vk::CommandBuffer)>& record_fn) {
    std::scoped_lock lk{exec_mutex};

    u32 ts_slot = 0xFFFFFFFFu;
    const vk::CommandBuffer cmdbuf = AcquireCmdBuf(async_tick, ts_slot);
    Check<"begin async compute cmdbuf">(
        cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
    if (ts_pool && ts_slot != 0xFFFFFFFFu) {
        cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, *ts_pool, ts_slot * 2u);
    }

    record_fn(cmdbuf);

    if (ts_pool && ts_slot != 0xFFFFFFFFu) {
        cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *ts_pool,
                               ts_slot * 2u + 1u);
        ts_pair_ticks[ts_slot] = async_tick;
        ts_pair_pending[ts_slot] = true;
    }
    Check<"end async compute cmdbuf">(cmdbuf.end());

    const vk::SemaphoreSubmitInfo wait_info{
        .semaphore = gfx_sem,
        .value = gfx_tick,
        .stageMask = wait_gfx_stage,
    };
    const vk::CommandBufferSubmitInfo cmd_info{
        .commandBuffer = cmdbuf,
    };
    const vk::SemaphoreSubmitInfo sig_info{
        .semaphore = timeline.Handle(),
        .value = async_tick,
        .stageMask = vk::PipelineStageFlagBits2::eAllCommands,
    };
    const vk::SubmitInfo2 submit{
        .waitSemaphoreInfoCount = 1,
        .pWaitSemaphoreInfos = &wait_info,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cmd_info,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &sig_info,
    };

    vk::Result res = vk::Result::eSuccess;
    if (shared_queue_mutex) {
        std::scoped_lock qlk{*shared_queue_mutex};
        res = queue.submit2(submit, nullptr);
    } else {
        res = queue.submit2(submit, nullptr);
    }
    Check<"submit async compute">(res);

    submitted_tick.store(async_tick, std::memory_order_release);
    BbStats::async_compute_submits.fetch_add(1u, std::memory_order_relaxed);
}

u64 AsyncComputeQueue::FlushGraphicsAndSubmit(
    Scheduler& gfx_scheduler, vk::PipelineStageFlags2 wait_gfx_stage,
    std::function<void(vk::CommandBuffer)> record_fn) {
    ASSERT(available);
    gfx_scheduler.EndRendering();
    const u64 gfx_tick = gfx_scheduler.CurrentTick();
    const vk::Semaphore gfx_sem = gfx_scheduler.GetWorkSemaphore()->Handle();
    const u64 async_tick = timeline.NextTick();
    last_issued_tick = async_tick;
    last_gfx_trigger_tick = gfx_tick;

    SubmitInfo info{};
    info.after_submit.push_back(
        [this, gfx_sem, gfx_tick, wait_gfx_stage, async_tick, fn = std::move(record_fn)]() mutable {
            ExecuteOnComputeQueue(gfx_sem, gfx_tick, wait_gfx_stage, async_tick, fn);
        });
    gfx_scheduler.Flush(info);
    return async_tick;
}

void AsyncComputeQueue::WaitIdle(Scheduler& gfx_scheduler) {
    if (!available || last_issued_tick == 0) {
        return;
    }
    // Wait until the graphics submission carrying our `after_submit` has entered the driver so
    // `submitted_tick >= last_issued_tick` is guaranteed before waiting on the timeline semaphore.
    if (last_gfx_trigger_tick > 0) {
        gfx_scheduler.WaitSubmitted(last_gfx_trigger_tick);
    }
    const u64 target = submitted_tick.load(std::memory_order_acquire);
    if (target > 0) {
        timeline.Wait(target);
        std::scoped_lock lk{exec_mutex};
        timeline.Refresh();
        CollectCompletedTimestamps();
    }
}

} // namespace Vulkan

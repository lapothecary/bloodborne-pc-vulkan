// SPDX-License-Identifier: GPL-2.0-or-later
// Sprint 1: Dedicated hardware Async Compute Queue manager.
//
// Submits independent compute waves (VSM cubemap blur + copy-back overlapped behind G-Buffer,
// NativePostFX Bloom + Auto-Exposure overlapped behind MotionBlur + DoF) on the GPU's compute-only
// queue family with exact Vulkan 1.3 timeline-semaphore ordering and optional GPU timestamp queries.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

#include "common/types.h"
#include "vulkan/timeline.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

class AsyncComputeQueue {
public:
    explicit AsyncComputeQueue(const Instance& instance);
    ~AsyncComputeQueue();

    AsyncComputeQueue(const AsyncComputeQueue&) = delete;
    AsyncComputeQueue& operator=(const AsyncComputeQueue&) = delete;

    [[nodiscard]] bool Available() const noexcept {
        return available;
    }
    [[nodiscard]] u32 QueueFamilyIndex() const noexcept {
        return queue_family;
    }
    [[nodiscard]] vk::Semaphore SemaphoreHandle() const noexcept {
        return timeline.Handle();
    }
    [[nodiscard]] u64 LastIssuedTick() const noexcept {
        return last_issued_tick;
    }

    /// Flushes `gfx_scheduler` (signaling its current graphics tick `T_g`) and schedules `record_fn`
    /// to record and submit on the dedicated async compute queue IMMEDIATELY after `T_g` enters the
    /// Vulkan driver (preserving strict submission order under `BB_ASYNC_SUBMIT=1`).
    /// Returns the async timeline tick `T_c` that the compute submission will signal upon completion.
    [[nodiscard]] u64 FlushGraphicsAndSubmit(
        Scheduler& gfx_scheduler, vk::PipelineStageFlags2 wait_gfx_stage,
        std::function<void(vk::CommandBuffer)> record_fn);

    /// Waits for all in-flight graphics-triggered async compute submissions to finish on the GPU.
    /// Safe to call before destroying or resizing resources shared with the async compute queue.
    void WaitIdle(Scheduler& gfx_scheduler);

private:
    struct CmdEntry {
        vk::CommandBuffer buffer{};
        u64 tick = 0;
        u32 ts_slot = 0xFFFFFFFFu;
    };

    vk::CommandBuffer AcquireCmdBuf(u64 async_tick, u32& out_ts_slot);
    void CollectCompletedTimestamps();
    void ExecuteOnComputeQueue(vk::Semaphore gfx_sem, u64 gfx_tick,
                               vk::PipelineStageFlags2 wait_gfx_stage, u64 async_tick,
                               const std::function<void(vk::CommandBuffer)>& record_fn);

    const Instance& instance;
    vk::Device device{};
    vk::Queue queue{};
    u32 queue_family = ~0u;
    bool available = false;
    std::mutex* shared_queue_mutex = nullptr;

    Semaphore timeline;
    vk::UniqueCommandPool pool;
    std::vector<CmdEntry> entries;
    size_t next_entry = 0;

    static constexpr u32 kMaxTsPairs = 32u;
    vk::UniqueQueryPool ts_pool;
    float ts_period_ns = 0.0f;
    u32 next_ts_pair = 0;
    std::array<u64, kMaxTsPairs> ts_pair_ticks{};
    std::array<bool, kMaxTsPairs> ts_pair_pending{};

    std::mutex exec_mutex;
    u64 last_issued_tick = 0;
    u64 last_gfx_trigger_tick = 0;
    std::atomic<u64> submitted_tick{0};
};

} // namespace Vulkan

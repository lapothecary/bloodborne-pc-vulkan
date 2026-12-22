// SPDX-License-Identifier: GPL-2.0-or-later
// bbport vulkan: descriptor sets for pipelines without push descriptors, allocated in batches
// per set layout from pools; a full pool is reset for reuse once the GPU is done with it.
#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <span>

#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>

#include "common/types.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Semaphore;

class DescriptorHeap {
public:
    DescriptorHeap(const Instance& instance, Semaphore* timeline,
                   std::span<const vk::DescriptorPoolSize> pool_sizes, u32 sets_per_pool = 4096);
    ~DescriptorHeap();

    vk::DescriptorSet Commit(vk::DescriptorSetLayout set_layout);

    /// B1 (M1-2): 4096-slot direct-mapped L1 SetFront descriptor-set cache for non-push sets.
    /// Returns a cached VkDescriptorSet belonging strictly to the active pool (zero
    /// vkAllocateDescriptorSets / vkUpdateDescriptorSets on hit), or allocates, updates, and
    /// caches a new set on miss. Automatically invalidated on pool rotation or any
    /// VkImageView / VkBuffer destruction (`InvalidateResourceEpoch()`).
    vk::DescriptorSet CommitOrCached(vk::DescriptorSetLayout set_layout,
                                     std::span<vk::WriteDescriptorSet> set_writes,
                                     bool* out_cache_hit = nullptr);

    /// Bumps the global resource generation whenever a VkImageView or VkBuffer is destroyed so
    /// cached descriptor sets can never reference a recycled or destroyed Vulkan handle.
    static void InvalidateResourceEpoch() noexcept {
        resource_epoch.fetch_add(1, std::memory_order_release);
    }

private:
    static constexpr u32 Batch = 32;
    static constexpr u32 SetFrontSize = 4096;
    static constexpr u32 SetFrontMask = SetFrontSize - 1;
    static constexpr u32 MaxCachedWrites = 48;
    using Sets = boost::container::static_vector<vk::DescriptorSet, Batch>;

    struct CachedWrite {
        u32 dst_binding = 0;
        u32 type = 0;
        u64 a = 0; ///< VkBuffer or VkImageView
        u64 b = 0; ///< offset or VkSampler
        u64 c = 0; ///< range or VkImageLayout
    };
    struct SetFrontEntry {
        u64 pool_epoch = 0;
        u64 res_epoch = 0;
        u64 hash = 0;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        vk::DescriptorSet set{};
        u16 num_writes = 0;
        std::array<CachedWrite, MaxCachedWrites> writes{};
    };

    /// A batch of sets of the layout from the current pool; false when it is full.
    bool AllocateBatch(vk::DescriptorSetLayout layout, Sets& sets);
    void NewPool();

    static std::atomic<u64> resource_epoch;

    vk::Device device;
    Semaphore* timeline;
    u32 sets_per_pool;
    std::span<const vk::DescriptorPoolSize> pool_sizes;
    vk::DescriptorPool pool;
    u64 pool_epoch = 1;
    std::unique_ptr<std::array<SetFrontEntry, SetFrontSize>> set_front;
    std::deque<std::pair<vk::DescriptorPool, u64>> full_pools; ///< with the tick they were in use
    tsl::robin_map<u64, Sets> free_sets;                      ///< by layout
};

} // namespace Vulkan

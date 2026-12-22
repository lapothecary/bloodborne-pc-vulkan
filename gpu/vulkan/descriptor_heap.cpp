// SPDX-License-Identifier: GPL-2.0-or-later
#include "vulkan/descriptor_heap.h"

#include <array>
#include <bit>
#include <cstdlib>

#include "common/assert.h"
#include "vulkan/instance.h"
#include "vulkan/timeline.h"

namespace Vulkan {

namespace {

inline u64 Mix64(u64 h, u64 v) noexcept {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

} // namespace

std::atomic<u64> DescriptorHeap::resource_epoch{1};

DescriptorHeap::DescriptorHeap(const Instance& instance, Semaphore* timeline_,
                               std::span<const vk::DescriptorPoolSize> pool_sizes_,
                               u32 sets_per_pool_)
    : device{instance.GetDevice()}, timeline{timeline_}, sets_per_pool{sets_per_pool_},
      pool_sizes{pool_sizes_} {
    NewPool();
}

DescriptorHeap::~DescriptorHeap() {
    device.destroyDescriptorPool(pool);
    for (const auto& [full, tick] : full_pools) {
        timeline->Wait(tick);
        device.destroyDescriptorPool(full);
    }
}

void DescriptorHeap::NewPool() {
    const auto [result, created] = device.createDescriptorPool({
        .flags = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind,
        .maxSets = sets_per_pool,
        .poolSizeCount = u32(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    });
    ASSERT_MSG(result == vk::Result::eSuccess, "descriptor pool: {}", vk::to_string(result));
    pool = created;
}

bool DescriptorHeap::AllocateBatch(vk::DescriptorSetLayout layout, Sets& sets) {
    std::array<vk::DescriptorSetLayout, Batch> layouts;
    layouts.fill(layout);
    sets.resize(Batch);
    const vk::DescriptorSetAllocateInfo info{
        .descriptorPool = pool,
        .descriptorSetCount = Batch,
        .pSetLayouts = layouts.data(),
    };
    const vk::Result result = device.allocateDescriptorSets(&info, sets.data());
    if (result == vk::Result::eSuccess) {
        return true;
    }
    ASSERT_MSG(result == vk::Result::eErrorOutOfPoolMemory ||
                   result == vk::Result::eErrorFragmentedPool,
               "descriptor set allocation: {}", vk::to_string(result));
    sets.clear();
    return false;
}

vk::DescriptorSet DescriptorHeap::Commit(vk::DescriptorSetLayout set_layout) {
    const u64 key = std::bit_cast<u64>(set_layout);
    auto it = free_sets.try_emplace(key).first;
    if (!it->second.empty()) {
        const vk::DescriptorSet set = it->second.back();
        it.value().pop_back();
        return set;
    }
    Sets sets;
    if (!AllocateBatch(set_layout, sets)) {
        // The pool is full: retired with the current tick; invalidate SetFront immediately so
        // no future draw ever binds a descriptor set belonging to a retired pool.
        ++pool_epoch;
        full_pools.emplace_back(pool, timeline->CurrentTick());
        if (const auto [oldest, tick] = full_pools.front(); timeline->IsFree(tick)) {
            pool = oldest;
            full_pools.pop_front();
            const vk::Result reset = device.resetDescriptorPool(pool);
            ASSERT_MSG(reset == vk::Result::eSuccess, "descriptor pool reset: {}",
                       vk::to_string(reset));
        } else {
            NewPool();
        }
        free_sets.clear();
        ASSERT_MSG(AllocateBatch(set_layout, sets), "descriptor sets from a fresh pool");
        it = free_sets.try_emplace(key).first;
    }
    const vk::DescriptorSet set = sets.back();
    sets.pop_back();
    it.value() = std::move(sets);
    return set;
}

vk::DescriptorSet DescriptorHeap::CommitOrCached(vk::DescriptorSetLayout set_layout,
                                                 std::span<vk::WriteDescriptorSet> set_writes,
                                                 bool* out_cache_hit) {
    if (out_cache_hit) {
        *out_cache_hit = false;
    }
    static const bool cache_enabled = [] {
        const char* env = std::getenv("BB_DESC_SET_CACHE");
        return !env || env[0] != '0';
    }();
    const bool cacheable = cache_enabled && !set_writes.empty() &&
                           set_writes.size() <= MaxCachedWrites;
    std::array<CachedWrite, MaxCachedWrites> key_writes{};
    u64 hash = 0;
    bool all_simple = cacheable;
    if (all_simple) {
        const u64 layout_u64 = std::bit_cast<u64>(static_cast<VkDescriptorSetLayout>(set_layout));
        hash = Mix64(layout_u64, static_cast<u64>(set_writes.size()));
        for (size_t i = 0; i < set_writes.size(); ++i) {
            const auto& w = set_writes[i];
            if (w.descriptorCount != 1u || w.dstArrayElement != 0u || w.pTexelBufferView) {
                all_simple = false;
                break;
            }
            CachedWrite cw{};
            cw.dst_binding = w.dstBinding;
            cw.type = static_cast<u32>(w.descriptorType);
            if (w.pBufferInfo && !w.pImageInfo) {
                const auto& bi = *w.pBufferInfo;
                cw.a = std::bit_cast<u64>(static_cast<VkBuffer>(bi.buffer));
                cw.b = static_cast<u64>(bi.offset);
                cw.c = static_cast<u64>(bi.range);
            } else if (w.pImageInfo && !w.pBufferInfo) {
                const auto& ii = *w.pImageInfo;
                cw.a = std::bit_cast<u64>(static_cast<VkImageView>(ii.imageView));
                cw.b = std::bit_cast<u64>(static_cast<VkSampler>(ii.sampler));
                cw.c = static_cast<u64>(ii.imageLayout);
            } else {
                all_simple = false;
                break;
            }
            key_writes[i] = cw;
            hash = Mix64(hash, (u64(cw.dst_binding) << 32) | u64(cw.type));
            hash = Mix64(hash, cw.a);
            hash = Mix64(hash, cw.b);
            hash = Mix64(hash, cw.c);
        }
    }

    const u64 cur_res_epoch = resource_epoch.load(std::memory_order_acquire);
    const VkDescriptorSetLayout raw_layout = static_cast<VkDescriptorSetLayout>(set_layout);
    if (all_simple) {
        if (!set_front) [[unlikely]] {
            set_front = std::make_unique<std::array<SetFrontEntry, SetFrontSize>>();
        }
        SetFrontEntry& slot = (*set_front)[hash & SetFrontMask];
        if (slot.pool_epoch == pool_epoch && slot.res_epoch == cur_res_epoch &&
            slot.hash == hash && slot.layout == raw_layout &&
            slot.num_writes == set_writes.size()) {
            bool match = true;
            for (size_t i = 0; i < set_writes.size(); ++i) {
                const auto& a = slot.writes[i];
                const auto& b = key_writes[i];
                if (a.dst_binding != b.dst_binding || a.type != b.type || a.a != b.a ||
                    a.b != b.b || a.c != b.c) {
                    match = false;
                    break;
                }
            }
            if (match) {
                if (out_cache_hit) {
                    *out_cache_hit = true;
                }
                return slot.set;
            }
        }
    }

    const vk::DescriptorSet desc_set = Commit(set_layout);
    for (auto& write : set_writes) {
        write.dstSet = desc_set;
    }
    device.updateDescriptorSets(
        vk::ArrayProxy<const vk::WriteDescriptorSet>{
            static_cast<u32>(set_writes.size()), set_writes.data()},
        {});

    if (all_simple) {
        SetFrontEntry& slot = (*set_front)[hash & SetFrontMask];
        slot.pool_epoch = pool_epoch;
        slot.res_epoch = cur_res_epoch;
        slot.hash = hash;
        slot.layout = raw_layout;
        slot.set = desc_set;
        slot.num_writes = static_cast<u16>(set_writes.size());
        for (size_t i = 0; i < set_writes.size(); ++i) {
            slot.writes[i] = key_writes[i];
        }
    }
    return desc_set;
}

} // namespace Vulkan

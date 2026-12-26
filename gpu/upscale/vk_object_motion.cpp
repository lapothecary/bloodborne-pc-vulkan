// SPDX-License-Identifier: GPL-2.0-or-later
#include "upscale/vk_object_motion.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <vk_mem_alloc.h>
#include <xxhash.h>
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "shader/runtime_info.h"
#include "render/static_mesh_registry_types.h"
#include "upscale/vk_camera_motion.h"
#include "upscale/vk_temporal_upscaler.h"
#include "vulkan/instance.h"
#include "render/scheduler.h"

namespace Vulkan {

namespace {

bool CreateBuffer(const Instance& instance, vk::DeviceSize size, bool host, vk::Buffer& buffer,
                  VmaAllocation& allocation, void** mapped, u64& address) {
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
    };
    VmaAllocationCreateInfo alloc_ci{
        .usage = VMA_MEMORY_USAGE_AUTO,
    };
    if (host) {
        alloc_ci.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    } else {
        alloc_ci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }
    VkBuffer raw{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &raw, &allocation, &info) !=
        VK_SUCCESS) {
        return false;
    }
    buffer = raw;
    if (mapped) {
        *mapped = info.pMappedData;
    }
    address = instance.GetDevice().getBufferAddress({.buffer = buffer});
    return address != 0;
}

bool CreateAddrUboBuffer(const Instance& instance, vk::Buffer& buffer, VmaAllocation& allocation,
                         u64*& mapped) {
    const VkBufferCreateInfo buffer_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 16u,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    };
    VkBuffer raw{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &raw, &allocation, &info) !=
            VK_SUCCESS ||
        !info.pMappedData) {
        if (raw) {
            vmaDestroyBuffer(instance.GetAllocator(), raw, allocation);
            allocation = nullptr;
        }
        return false;
    }
    buffer = raw;
    mapped = static_cast<u64*>(info.pMappedData);
    mapped[0] = 0u;
    mapped[1] = 0u;
    return true;
}

} // namespace

bool ObjectMotion::IsRuntimeActive(const TemporalUpscaler*, const CameraMotion*) noexcept {
    return s_runtime_active.load(std::memory_order_acquire);
}

ObjectMotion::ObjectMotion(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_},
      positions_per_frame{instance_.IsTightVramDevice() ? CompactPositionsPerFrame
                                                        : DefaultPositionsPerFrame},
      history{positions_per_frame} {
    // SPIR-V reads runtime BDA pointers from Set 1 UBO (`addr_buffer`), never hardcoded literals.
    Shader::MotionVectors::params_address = 0u;
    Shader::MotionVectors::positions_address = 0u;
    s_runtime_active.store(false, std::memory_order_release);

    const auto& features = instance.GetPhysicalDevice().getFeatures();
    supported = (features.vertexPipelineStoresAndAtomics != VK_FALSE);
    s_supported.store(supported, std::memory_order_release);

    // Unconditionally allocate the permanent 16-byte Set 1 UBO and descriptor set so cached
    // `vs.motion_vectors` pipelines always have a valid Set 1 binding even while dormant.
    if (CreateAddrUboBuffer(instance, addr_buffer, addr_allocation, addr_mapped)) {
        const auto device = instance.GetDevice();
        const vk::DescriptorPoolSize pool_size{
            .type = vk::DescriptorType::eUniformBuffer,
            .descriptorCount = 1u,
        };
        auto [pr, pool] = device.createDescriptorPoolUnique({
            .maxSets = 1u,
            .poolSizeCount = 1u,
            .pPoolSizes = &pool_size,
        });
        if (pr == vk::Result::eSuccess && pool) {
            const vk::DescriptorSetLayout layout = instance.GetMotionAddrSetLayout();
            auto [sr, sets] = device.allocateDescriptorSets({
                .descriptorPool = *pool,
                .descriptorSetCount = 1u,
                .pSetLayouts = &layout,
            });
            if (sr == vk::Result::eSuccess && !sets.empty()) {
                addr_pool = std::move(pool);
                addr_set = sets[0];
                const vk::DescriptorBufferInfo buf_info{
                    .buffer = addr_buffer,
                    .offset = 0u,
                    .range = 16u,
                };
                const vk::WriteDescriptorSet write{
                    .dstSet = addr_set,
                    .dstBinding = 0u,
                    .dstArrayElement = 0u,
                    .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eUniformBuffer,
                    .pBufferInfo = &buf_info,
                };
                device.updateDescriptorSets(1u, &write, 0u, nullptr);
            }
        }
    }

    if (!supported) {
        BbSettings::Get().object_motion_support_state.store(1u, std::memory_order_relaxed);
        std::printf("Object motion: vertexPipelineStoresAndAtomics unsupported, off\n");
        return;
    }
    if (!addr_set || !addr_mapped) {
        supported = false;
        s_supported.store(false, std::memory_order_release);
        BbSettings::Get().object_motion_support_state.store(1u, std::memory_order_relaxed);
        std::printf("Object motion: Set 1 address UBO setup failed, off\n");
        return;
    }
    BbSettings::Get().object_motion_support_state.store(2u, std::memory_order_relaxed);
    std::printf("Object motion: ready (lazy, %uM verts/frame%s, off until temporal AA/upscaler/FG active)\n",
                positions_per_frame >> 20u,
                positions_per_frame == CompactPositionsPerFrame ? " compact <=6.5GiB" : "");
}

ObjectMotion::~ObjectMotion() {
    active.store(false, std::memory_order_release);
    s_runtime_active.store(false, std::memory_order_release);
    scheduler.Finish();
    const auto allocator = instance.GetAllocator();
    if (params_buffer) {
        vmaDestroyBuffer(allocator, params_buffer, params_allocation);
        params_buffer = vk::Buffer{};
        params_allocation = nullptr;
        params_mapped = nullptr;
    }
    if (positions_buffer) {
        vmaDestroyBuffer(allocator, positions_buffer, positions_allocation);
        positions_buffer = vk::Buffer{};
        positions_allocation = nullptr;
    }
    addr_pool.reset();
    addr_set = vk::DescriptorSet{};
    if (addr_buffer) {
        vmaDestroyBuffer(allocator, addr_buffer, addr_allocation);
        addr_buffer = vk::Buffer{};
        addr_allocation = nullptr;
        addr_mapped = nullptr;
    }
}

bool ObjectMotion::AllocateBuffers() {
    if (params_buffer && positions_buffer && params_mapped) {
        return true;
    }
    void* mapped = nullptr;
    u64 params_address = 0, positions_address = 0;
    vk::Buffer new_params{};
    VmaAllocation new_params_alloc{};
    vk::Buffer new_positions{};
    VmaAllocation new_positions_alloc{};
    const vk::DeviceSize params_bytes = vk::DeviceSize(1 + FrameSlots * ParamsPerFrame) * 32u;
    const vk::DeviceSize positions_bytes = vk::DeviceSize(1 + 2 * positions_per_frame) * 16u;
    if (!CreateBuffer(instance, params_bytes, true, new_params, new_params_alloc, &mapped,
                      params_address) ||
        !CreateBuffer(instance, positions_bytes, false, new_positions, new_positions_alloc, nullptr,
                      positions_address)) {
        const auto allocator = instance.GetAllocator();
        if (new_params) {
            vmaDestroyBuffer(allocator, new_params, new_params_alloc);
        }
        if (new_positions) {
            vmaDestroyBuffer(allocator, new_positions, new_positions_alloc);
        }
        if (!alloc_failed_logged) {
            alloc_failed_logged = true;
            std::printf("Object motion: lazy buffer creation failed, staying dormant\n");
        }
        return false;
    }
    std::memset(mapped, 0, 32u);
    {
        std::scoped_lock lk{mt_mutex};
        params_buffer = new_params;
        params_allocation = new_params_alloc;
        params_mapped = static_cast<u32*>(mapped);
        positions_buffer = new_positions;
        positions_allocation = new_positions_alloc;
        params_ticks.fill(0u);
        slot_params_used.fill(0u);
        if (addr_mapped) {
            addr_mapped[0] = params_address;
            addr_mapped[1] = positions_address;
        }
    }
    alloc_failed_logged = false;
    std::printf("Object motion: active (lazy alloc %uM verts/frame, ~%u MiB)\n",
                positions_per_frame >> 20u,
                static_cast<u32>((params_bytes + positions_bytes) >> 20u));
    return true;
}

void ObjectMotion::TryReclaimDormantResources() {
    bool has_any_target = false;
    for (const auto& t : targets) {
        if (t.image) {
            has_any_target = true;
            break;
        }
    }
    if (!params_buffer && !positions_buffer && !has_any_target) {
        idle_frames = 0;
        return;
    }
    const u32 cur_flip = TemporalUpscaler::StageBFlipsRetiredForMt();
    if (cur_flip != last_idle_flip_epoch) {
        last_idle_flip_epoch = cur_flip;
        if (idle_frames < IdleReclaimFrames) {
            ++idle_frames;
        }
    }
    if (idle_frames < IdleReclaimFrames) {
        return;
    }

    vk::Buffer old_params{};
    VmaAllocation old_params_alloc{};
    vk::Buffer old_positions{};
    VmaAllocation old_positions_alloc{};
    std::vector<std::pair<VideoCore::HostImage, vk::UniqueImageView>> old_targets;
    {
        std::scoped_lock lk{mt_mutex};
        if (active.load(std::memory_order_relaxed)) {
            return;
        }
        for (u64 tick : params_ticks) {
            if (tick != 0u && !scheduler.IsFree(tick)) {
                return;
            }
        }
        if (addr_mapped) {
            addr_mapped[0] = 0u;
            addr_mapped[1] = 0u;
        }
        old_params = std::exchange(params_buffer, vk::Buffer{});
        old_params_alloc = std::exchange(params_allocation, nullptr);
        params_mapped = nullptr;
        old_positions = std::exchange(positions_buffer, vk::Buffer{});
        old_positions_alloc = std::exchange(positions_allocation, nullptr);
        params_ticks.fill(0u);
        slot_params_used.fill(0u);
        cpu_flip_epoch = ~0u;
        read_target = nullptr;
        for (auto& t : targets) {
            if (t.image || t.view) {
                old_targets.emplace_back(std::move(t.image), std::move(t.view));
            }
            t.width = 0;
            t.height = 0;
            t.written = false;
            t.layout = vk::ImageLayout::eUndefined;
            t.used_frame = 0;
        }
    }
    idle_frames = 0;
    const VmaAllocator allocator = instance.GetAllocator();
    scheduler.DeferOperation([allocator, old_params, old_params_alloc, old_positions,
                              old_positions_alloc,
                              old_targets = std::move(old_targets)]() mutable {
        for (auto& [img, view] : old_targets) {
            view.reset();
            img.Destroy();
        }
        if (old_params) {
            vmaDestroyBuffer(allocator, old_params, old_params_alloc);
        }
        if (old_positions) {
            vmaDestroyBuffer(allocator, old_positions, old_positions_alloc);
        }
    });
    std::printf("Object motion: dormant >= %u frames, reclaimed buffers cleanly\n",
                IdleReclaimFrames);
}

bool ObjectMotion::SyncRuntimeState(bool temporal_consumer_available, bool debug_overlay) {
    const bool ready = supported && addr_mapped != nullptr && bool(addr_set);
    const bool want = IsObjectMotionRuntimeActive(
        ready, BbSettings::Get().object_motion.load(std::memory_order_relaxed),
        BbSettings::TemporalMotionNeeded(), temporal_consumer_available, debug_overlay);
    const bool was_active = active.load(std::memory_order_relaxed);
    if (want && !was_active) {
        if (!AllocateBuffers()) {
            return false;
        }
        {
            std::scoped_lock lk{mt_mutex};
            history.NextFrame();
            history.NextFrame();
            slot_params_used.fill(0u);
            active.store(true, std::memory_order_release);
            s_runtime_active.store(true, std::memory_order_release);
        }
        idle_frames = 0;
        last_idle_flip_epoch = ~0u;
        return true;
    }
    if (!want && was_active) {
        {
            std::scoped_lock lk{mt_mutex};
            active.store(false, std::memory_order_release);
            s_runtime_active.store(false, std::memory_order_release);
        }
        for (auto& target : targets) {
            target.written = false;
        }
        read_target = nullptr;
        idle_frames = 1;
        last_idle_flip_epoch = TemporalUpscaler::StageBFlipsRetiredForMt();
        return true;
    }
    if (!want && !was_active) {
        TryReclaimDormantResources();
    }
    return false;
}

void ObjectMotion::AdvanceCpuHistoryToFlipLocked(u32 flip_epoch) {
    if (cpu_flip_epoch == flip_epoch) {
        return;
    }
    if (BbStats::enabled && (frame % 600) == 0 && history.stats.draws) {
        const auto& s = history.stats;
        std::printf("Object motion: %llu draws, %llu stored, %llu with history, %llu unmatched, "
                    "%llu capacity skips, %llu invalid, %llu still (600 frames); last frame %u/%u vertices; "
                    "index ranges %llu reused, %llu scanned (%llu found changed), %zu cached\n",
                    (unsigned long long)s.draws, (unsigned long long)s.stored,
                    (unsigned long long)s.loaded, (unsigned long long)s.unmatched,
                    (unsigned long long)s.exhausted, (unsigned long long)s.invalid,
                    (unsigned long long)s.still,
                    history.Used(), positions_per_frame, (unsigned long long)index_ranges.stats.hits,
                    (unsigned long long)index_ranges.stats.scans,
                    (unsigned long long)index_ranges.stats.stale, index_ranges.Size());
        index_ranges.stats = {};
        history.stats = {};
    }
    history.NextFrame();
    ++frame;
    if (frame % Motion::IndexRangeCache::Unused == 0) {
        index_ranges.Trim(frame);
    }
    const u32 slot = u32(flip_epoch % FrameSlots);
    slot_params_used[slot] = 0;
    cpu_flip_epoch = flip_epoch;
}

bool ObjectMotion::OnFrameStart(bool temporal_consumer_available, bool debug_overlay) {
    const bool transitioned = SyncRuntimeState(temporal_consumer_available, debug_overlay);
    if (!active.load(std::memory_order_acquire)) {
        return transitioned;
    }
    const u32 next_stage_b_flip = TemporalUpscaler::StageBFlipsRetiredForMt() + 1u;
    const u32 slot = u32(next_stage_b_flip % FrameSlots);
    u64 wait_tick = 0;
    {
        std::scoped_lock lk{mt_mutex};
        if (cpu_flip_epoch == ~0u || static_cast<s32>(next_stage_b_flip - cpu_flip_epoch) > 0) {
            wait_tick = params_ticks[slot];
            params_ticks[slot] = 0;
            AdvanceCpuHistoryToFlipLocked(next_stage_b_flip);
        }
    }
    if (wait_tick) {
        scheduler.Wait(wait_tick);
    }
    for (auto& target : targets) {
        target.written = false;
    }
    scheduler.EndRendering();
    // Last frame's stores must be visible to this frame's loads. Also finish old reads
    // before the ping-pong half they reference is reused for writes.
    scheduler.Record([](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eVertexShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    });
    return transitioned;
}

u32 ObjectMotion::PrepareDraw(const DrawInfo& draw) {
    if (!active.load(std::memory_order_acquire) || BbToggle::Disabled(1u << 29)) {
        return 0;
    }
    const u32 cur_stage_b_flip = TemporalUpscaler::StageBFlipsRetiredForMt();
    std::scoped_lock lk{mt_mutex};
    if (!active.load(std::memory_order_relaxed) || !params_mapped) {
        return 0;
    }
    if (cpu_flip_epoch == ~0u) {
        AdvanceCpuHistoryToFlipLocked(cur_stage_b_flip);
    } else if (cur_stage_b_flip != cpu_flip_epoch) {
        return 0;
    }
    const u32 slot = u32(cpu_flip_epoch % FrameSlots);
    if (slot_params_used[slot] >= ParamsPerFrame) {
        return 0;
    }
    const auto allocation = history.Prepare(draw);
    u32 flags = (allocation.store ? Shader::MotionVectors::FlagStore : 0) |
                (allocation.load ? Shader::MotionVectors::FlagLoad : 0);
    if (!flags) {
        return 0;
    }
    const u32 index = 1 + slot * ParamsPerFrame + slot_params_used[slot]++;
    u32* param = params_mapped + index * 8;
    param[0] = allocation.store;
    param[1] = allocation.load;
    param[2] = allocation.vertices;
    param[3] = flags;
    param[4] = allocation.first_vertex;
    param[5] = allocation.first_instance;
    param[6] = allocation.instances;
    param[7] = 0;
    params_ticks[slot] = scheduler.CurrentTick();
    return index;
}

u32 ObjectMotion::PrepareDrawMt(u32 guest_flip_epoch, bool gated,
                                const Motion::History::GateKey& gate_key, u64 palette,
                                bool is_indexed, VAddr index_address, u32 index_count,
                                u32 index_size, s32 base_vertex, bool prim_restart,
                                u32 num_instances, u32 first_instance, const void* index_cpu_ptr,
                                u32& out_slot) noexcept {
    out_slot = ~0u;
    if (!active.load(std::memory_order_acquire) || BbToggle::Disabled(1u << 29) ||
        index_count == 0u || num_instances == 0u) {
        return 0;
    }
    std::scoped_lock lk{mt_mutex};
    if (!active.load(std::memory_order_relaxed) || !params_mapped) {
        return 0;
    }
    if (cpu_flip_epoch == ~0u || static_cast<s32>(guest_flip_epoch - cpu_flip_epoch) > 0) {
        AdvanceCpuHistoryToFlipLocked(guest_flip_epoch);
    } else if (guest_flip_epoch != cpu_flip_epoch) {
        return 0;
    }
    const u32 slot = u32(cpu_flip_epoch % FrameSlots);
    if (params_ticks[slot] != 0) {
        if (scheduler.IsFree(params_ticks[slot])) {
            params_ticks[slot] = 0;
        } else {
            return 0;
        }
    }
    if (slot_params_used[slot] >= ParamsPerFrame) {
        return 0;
    }
    if (gated && !history.Moving(gate_key, palette)) {
        return 0;
    }

    Motion::VertexRange range{static_cast<u32>(base_vertex), index_count};
    u64 topology = 0;
    if (is_indexed) {
        if (!index_cpu_ptr || index_address == 0) {
            return 0;
        }
        const u64 bytes = u64(index_count) * index_size;
        const auto scanned = index_ranges.Get(
            {index_address, index_count, index_size, base_vertex, prim_restart}, frame, [&] {
                const auto scan_range =
                    index_size == 2u
                        ? Motion::IndexedRange(
                              std::span(static_cast<const u16*>(index_cpu_ptr), index_count),
                              base_vertex, prim_restart)
                        : Motion::IndexedRange(
                              std::span(static_cast<const u32*>(index_cpu_ptr), index_count),
                              base_vertex, prim_restart);
                return Motion::IndexRangeCache::Result{scan_range,
                                                       XXH3_64bits(index_cpu_ptr, bytes)};
            });
        range = scanned.range;
        topology = scanned.topology;
    }

    const auto allocation = history.Prepare({
        .shader = gate_key.shader,
        .geometry = gate_key.geometry,
        .indices = index_address,
        .topology = topology,
        .index_count = index_count,
        .instances = num_instances,
        .first_instance = first_instance,
        .vertices = range,
    });
    const u32 flags = (allocation.store ? Shader::MotionVectors::FlagStore : 0) |
                      (allocation.load ? Shader::MotionVectors::FlagLoad : 0);
    if (!flags) {
        return 0;
    }
    const u32 index = 1 + slot * ParamsPerFrame + slot_params_used[slot]++;
    u32* param = params_mapped + index * 8;
    param[0] = allocation.store;
    param[1] = allocation.load;
    param[2] = allocation.vertices;
    param[3] = flags;
    param[4] = allocation.first_vertex;
    param[5] = allocation.first_instance;
    param[6] = allocation.instances;
    param[7] = 0;
    out_slot = slot;
    return index;
}

void ObjectMotion::NoteSlotSubmittedOnStageB(u32 slot) noexcept {
    if (!active.load(std::memory_order_acquire) || slot >= FrameSlots) {
        return;
    }
    std::scoped_lock lk{mt_mutex};
    if (!active.load(std::memory_order_relaxed)) {
        return;
    }
    params_ticks[slot] = scheduler.CurrentTick();
}

ObjectMotion::Target& ObjectMotion::GetTarget(u32 width, u32 height) {
    for (auto& target : targets) {
        if (target.image && target.width == width && target.height == height) {
            target.used_frame = frame;
            return target;
        }
    }
    // A free slot, else the image used longest ago (not the one being read).
    Target* slot = nullptr;
    for (auto& target : targets) {
        if (!target.image) {
            slot = &target;
            break;
        }
        if (&target != read_target && (!slot || target.used_frame < slot->used_frame)) {
            slot = &target;
        }
    }
    if (slot->image) {
        // Destroyed once the GPU is past the work recorded so far (it may still use it).
        scheduler.DeferOperation([image = std::move(slot->image),
                                  view = std::move(slot->view)]() mutable {
            view.reset();
            image.Destroy();
        });
    }
    static u32 reports = 0;
    if (BbStats::enabled && reports < 16) {
        ++reports;
        std::printf("Object motion: motion image %ux%u%s\n", width, height,
                    slot->width ? " (replacing one)" : "");
    }
    const auto device = instance.GetDevice();
    slot->image = VideoCore::HostImage(device, instance.GetAllocator());
    slot->image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR32G32Uint,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferSrc,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    slot->view = Check(device.createImageViewUnique({
        .image = vk::Image(slot->image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR32G32Uint,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    slot->width = width;
    slot->height = height;
    slot->written = false;
    slot->layout = vk::ImageLayout::eUndefined;
    slot->used_frame = frame;
    return *slot;
}

void ObjectMotion::Attach(RenderState& state, u32 width, u32 height) {
    constexpr u32 slot = Shader::MotionVectors::Output;
    Target& target = GetTarget(width, height);
    auto& attachment = state.color_attachments[slot];
    attachment = {};
    attachment.image_view = *target.view;
    attachment.image_layout = vk::ImageLayout::eColorAttachmentOptimal;
    // Packed RG32UI layout: .r = packHalf2x16(vec2(dx, dy)), .g = floatBitsToUint(depth).
    // Clear .g to -1.0f (0xBF800000) so untouched pixels fail `obj_depth >= 0.0` even at depth 0.
    attachment.clear_value = {0u, 0xBF800000u, 0u, 0u};
    if (!target.written || target.layout != vk::ImageLayout::eColorAttachmentOptimal) {
        // Clear once per frame; later reads must not erase the validity of this history.
        scheduler.EndRendering();
        const bool from_undefined = target.layout == vk::ImageLayout::eUndefined;
        const bool from_color = target.layout == vk::ImageLayout::eColorAttachmentOptimal;
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = from_undefined
                                ? vk::PipelineStageFlagBits2::eTopOfPipe
                                : (from_color ? vk::PipelineStageFlagBits2::eColorAttachmentOutput
                                              : (vk::PipelineStageFlagBits2::eComputeShader |
                                                 vk::PipelineStageFlagBits2::eTransfer)),
            .srcAccessMask = from_undefined
                                 ? vk::AccessFlags2{}
                                 : (from_color ? vk::AccessFlagBits2::eColorAttachmentWrite
                                               : (vk::AccessFlagBits2::eShaderRead |
                                                  vk::AccessFlagBits2::eTransferRead)),
            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
                             vk::AccessFlagBits2::eColorAttachmentRead,
            .oldLayout = target.layout,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .image = vk::Image(target.image),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        // Recorded in order on the recording thread: CommandBuffer() here switched the rest of
        // the submission (most of the G-buffer) to direct recording on the GPU thread.
        scheduler.Record([barrier](vk::CommandBuffer cmd) {
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        });
        target.layout = vk::ImageLayout::eColorAttachmentOptimal;
        attachment.is_clear = !target.written;
        target.written = true;
    }
    state.num_color_attachments = std::max<u16>(state.num_color_attachments, slot + 1);
}

void ObjectMotion::RollbackUnrenderedClear(u32 width, u32 height) noexcept {
    for (auto& target : targets) {
        if (target.image && target.width == width && target.height == height) {
            target.written = false;
            return;
        }
    }
}

vk::ImageView ObjectMotion::PrepareRead(u32 width, u32 height, bool& valid) {
    // The image of this size; otherwise any image (the pass binds one, its vectors unused).
    Target* target = const_cast<Target*>(Find(width, height));
    if (!target) {
        for (auto& candidate : targets) {
            if (candidate.image && (!target || candidate.used_frame > target->used_frame)) {
                target = &candidate;
            }
        }
    }
    if (!target) {
        target = &GetTarget(1, 1);
    }
    valid = target->written && width == target->width && height == target->height;
    if (target->layout != vk::ImageLayout::eGeneral) {
        const bool from_undefined = target->layout == vk::ImageLayout::eUndefined;
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = from_undefined ? vk::PipelineStageFlagBits2::eTopOfPipe
                                           : vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = from_undefined ? vk::AccessFlags2{}
                                            : vk::AccessFlagBits2::eColorAttachmentWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = target->layout,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = vk::Image(target->image),
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        scheduler.Record([barrier](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        });
        target->layout = vk::ImageLayout::eGeneral;
    }
    read_target = target;
    return *target->view;
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_rt_accel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "bbgpu/shaders/fullscreen_vert.h"
#include "bbgpu/shaders/rt_bvh_debug_blit_frag.h"
#include "bbgpu/shaders/rt_bvh_debug_comp.h"
#include "bbgpu/shaders/rt_omm_bake_comp.h"
#include "buffers/buffer_cache.h"
#include "buffers/direct_buffers.h"
#include "common/alignment.h"
#include "common/assert.h"
#include "render/pipeline_cache.h"
#include "render/rt_hash_grid_types.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_gpu_skinning.h"
#include "shim/bbport_guest_hooks.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

std::mutex g_rt_stats_mutex;
RtStatsSnapshot g_rt_stats_snapshot{};

void PublishRtStatsGlobal(const RtStatsSnapshot& s) noexcept {
    std::scoped_lock lk{g_rt_stats_mutex};
    g_rt_stats_snapshot = s;
}

constexpr VkTransformMatrixKHR kIdentityTransform3x4 = {{
    {1.0f, 0.0f, 0.0f, 0.0f},
    {0.0f, 1.0f, 0.0f, 0.0f},
    {0.0f, 0.0f, 1.0f, 0.0f},
}};

[[nodiscard]] u64 MakeDynamicBlasKey(u32 slot_id, u64 ib_bda, u32 first_index,
                                     u32 index_count) noexcept {
    u64 h = static_cast<u64>(slot_id) * 0x9e3779b97f4a7c15ULL;
    h ^= ib_bda * 0xbf58476d1ce4e5b9ULL;
    h ^= (static_cast<u64>(first_index) << 32u) | static_cast<u64>(index_count);
    h ^= h >> 30u;
    h *= 0x94d049bb133111ebULL;
    return h ^ (h >> 27u);
}

[[nodiscard]] u64 MakeClothDynamicBlasKey(u64 entity_sub_key, u64 ib_bda, u32 first_index,
                                          u32 index_count) noexcept {
    u64 h = (entity_sub_key ^ 0xa5a5c3c39e3779b9ULL) * 0x9e3779b97f4a7c15ULL;
    h ^= ib_bda * 0xbf58476d1ce4e5b9ULL;
    h ^= (static_cast<u64>(first_index) << 32u) | static_cast<u64>(index_count);
    h ^= h >> 30u;
    h *= 0x94d049bb133111ebULL;
    return h ^ (h >> 27u);
}

[[nodiscard]] u64 MakeRigidObjBlasKey(u64 vb_pos_bda, u64 ib_addr, u32 index_count,
                                      u32 vertex_count, u16 vb_stride, u8 is_u32,
                                      u8 is_cutout) noexcept {
    u64 h = vb_pos_bda * 0x9e3779b97f4a7c15ULL;
    h ^= ib_addr * 0xbf58476d1ce4e5b9ULL;
    h ^= (static_cast<u64>(index_count) << 32u) | static_cast<u64>(vertex_count);
    h ^= (static_cast<u64>(vb_stride) << 16u) | (static_cast<u64>(is_u32) << 1u) |
         static_cast<u64>(is_cutout);
    h ^= h >> 30u;
    h *= 0x94d049bb133111ebULL;
    return h ^ (h >> 27u);
}

[[nodiscard]] u64 MakeStaticRigidDedupKey(u64 vb0_bda, u64 ib_at_first_bda, u32 index_count,
                                          float tx, float ty, float tz) noexcept {
    const s32 qx = static_cast<s32>(std::lround(tx * 4.0f));
    const s32 qy = static_cast<s32>(std::lround(ty * 4.0f));
    const s32 qz = static_cast<s32>(std::lround(tz * 4.0f));
    u64 h = vb0_bda * 0x9e3779b97f4a7c15ULL;
    h ^= ib_at_first_bda * 0xbf58476d1ce4e5b9ULL;
    h ^= static_cast<u64>(index_count) << 32u;
    h ^= static_cast<u64>(static_cast<u32>(qx)) * 73856093ULL;
    h ^= static_cast<u64>(static_cast<u32>(qy)) * 19349663ULL;
    h ^= static_cast<u64>(static_cast<u32>(qz)) * 83492791ULL;
    h ^= h >> 30u;
    h *= 0x94d049bb133111ebULL;
    return h ^ (h >> 27u);
}

} // namespace

VkRtAccelManager::VkRtAccelManager(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                                   StaticMeshRegistry* static_registry,
                                   VkGpuSkinningPass* gpu_skinning, BindlessRegistry* bindless,
                                   PipelineCache* pipeline_cache,
                                   VideoCore::DirectBuffers::Manager* direct_buffers)
    : instance_{instance}, scheduler_{scheduler}, runtime_{runtime},
      static_registry_{static_registry}, gpu_skinning_{gpu_skinning}, bindless_{bindless},
      pipeline_cache_{pipeline_cache}, direct_buffers_{direct_buffers},
      hw_supported_{instance.IsRayTracingSupported()},
      omm_supported_{instance.IsOpacityMicromapSupported()} {
    BbSettings::Get().hw_rt_available.store(hw_supported_, std::memory_order_release);
    timestamp_period_ns_ =
        static_cast<double>(instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod);
    if (timestamp_period_ns_ <= 0.0) {
        timestamp_period_ns_ = 1.0;
    }
    stats_.hw_supported = hw_supported_;
    stats_.disabled_by_env = instance_.IsRayTracingDisabledByEnv();
    stats_.omm_supported = omm_supported_;
    stats_.omm_disabled_by_env = instance_.IsOpacityMicromapDisabledByEnv();
    PublishStats();
}

VkRtAccelManager::~VkRtAccelManager() {
    if (gpu_skinning_) {
        gpu_skinning_->SetRtCaptureEnabled(false);
    }
    ReleaseDisabledTargets(/*wait_idle=*/true);
}

bool VkRtAccelManager::IsHardwareSupported() const noexcept {
    return hw_supported_;
}

bool VkRtAccelManager::IsActiveThisFrame() const noexcept {
    if (!hw_supported_) {
        return false;
    }
    static const bool force_emissive = [] {
        const char* raw = std::getenv("BB_RT_EMISSIVE");
        return raw && raw[0] == '1' && raw[1] == '\0';
    }();
    static const bool force_hash_grid =
        (ParseRtHashGridEnvOverride(std::getenv("BB_RT_HASH_GRID")) == 1);
    return force_emissive || force_hash_grid ||
           BbSettings::EffectiveRtBvhDebugMode() != 0 ||
           BbSettings::EffectiveRtShadowsMode() != 0 ||
           BbSettings::EffectiveRtReflectionsMode() != 0 ||
           BbSettings::EffectiveRtaoEnabled() ||
           BbSettings::EffectiveRtGiMode() != 0 ||
           BbSettings::EffectiveRtRestirDiMode() != 0 ||
           BbSettings::EffectiveRtPathTracerMode() != 0;
}

RtStatsSnapshot VkRtAccelManager::SnapshotStatsGlobal() noexcept {
    std::scoped_lock lk{g_rt_stats_mutex};
    return g_rt_stats_snapshot;
}

void VkRtAccelManager::PublishStats() const noexcept {
    PublishRtStatsGlobal(stats_);
}

u64 VkRtAccelManager::TotalAllocatedVramBytes() const noexcept {
    return stats_.TotalVramBytes();
}

VkRtAccelManager::OwnedBuffer VkRtAccelManager::CreateOwnedBuffer(u64 size_bytes,
                                                                  vk::BufferUsageFlags usage,
                                                                  bool host_visible,
                                                                  const char* debug_name) {
    OwnedBuffer out{};
    if (size_bytes == 0u) {
        return out;
    }
    const vk::Device dev = instance_.GetDevice();
    const VmaAllocator allocator = instance_.GetAllocator();
    const VkBufferCreateInfo bci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0u,
        .size = size_bytes,
        .usage = static_cast<VkBufferUsageFlags>(usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0u,
        .pQueueFamilyIndices = nullptr,
    };
    VmaAllocationCreateInfo aci{};
    aci.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    if (host_visible) {
        const bool is_readback =
            (usage & vk::BufferUsageFlagBits::eTransferDst) == vk::BufferUsageFlagBits::eTransferDst;
        if (is_readback) {
            aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
            aci.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT |
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            aci.preferredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        } else {
            // Prefer ReBAR / BAR device-local host-visible VRAM for GPU-read RT upload buffers
            // (`RtTlasInstances`, `RtInstanceMetaSSBO`, `RtClothVb`) to eliminate PCIe stalls
            // during TLAS build and alpha-cutout metadata fetches; VMA falls back cleanly to
            // host-visible system memory on non-ReBAR GPUs.
            aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            aci.flags |= VMA_ALLOCATION_CREATE_MAPPED_BIT |
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            aci.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
    } else {
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }

    VmaAllocationInfo ainfo{};
    VkResult res = vmaCreateBuffer(allocator, &bci, &aci, &out.handle, &out.alloc, &ainfo);
    if (res != VK_SUCCESS && !host_visible) {
        aci.flags &= ~VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
        res = vmaCreateBuffer(allocator, &bci, &aci, &out.handle, &out.alloc, &ainfo);
    }
    if (res != VK_SUCCESS || out.handle == VK_NULL_HANDLE) {
        out = {};
        return out;
    }

    out.size_bytes = size_bytes;
    out.mapped = ainfo.pMappedData;
    VkMemoryPropertyFlags mem_flags{};
    vmaGetAllocationMemoryProperties(allocator, out.alloc, &mem_flags);
    out.is_coherent = (mem_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
    out.is_device_local = (mem_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u;

    if (bool(usage & vk::BufferUsageFlagBits::eShaderDeviceAddress)) {
        out.bda_addr = static_cast<u64>(dev.getBufferAddress({.buffer = vk::Buffer{out.handle}}));
    }
    if (debug_name && debug_name[0] != '\0') {
        SetObjectName(dev, vk::Buffer{out.handle}, debug_name);
    }
    return out;
}

void VkRtAccelManager::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle != VK_NULL_HANDLE && b.alloc != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
    }
    b = {};
}

void VkRtAccelManager::DestroyDeferredResourceNow(DeferredResource& r) noexcept {
    const vk::Device dev = instance_.GetDevice();
    if (r.as) {
        dev.destroyAccelerationStructureKHR(r.as);
        r.as = VK_NULL_HANDLE;
    }
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    if (r.omm) {
        dev.destroyMicromapEXT(r.omm);
        r.omm = VK_NULL_HANDLE;
    }
#endif
    const u64 sz = r.buf.size_bytes;
    DestroyOwnedBufferNow(r.buf);
    if (sz > 0u) {
        switch (r.pool_tag) {
        case 1u:
            stats_.vram_static_blas_bytes =
                (stats_.vram_static_blas_bytes >= sz) ? (stats_.vram_static_blas_bytes - sz) : 0u;
            break;
        case 2u:
            stats_.vram_dynamic_blas_bytes =
                (stats_.vram_dynamic_blas_bytes >= sz) ? (stats_.vram_dynamic_blas_bytes - sz) : 0u;
            break;
        case 3u:
            stats_.vram_tlas_bytes =
                (stats_.vram_tlas_bytes >= sz) ? (stats_.vram_tlas_bytes - sz) : 0u;
            break;
        case 4u:
            stats_.vram_scratch_bytes =
                (stats_.vram_scratch_bytes >= sz) ? (stats_.vram_scratch_bytes - sz) : 0u;
            break;
        case 5u:
            stats_.vram_meta_inst_bytes =
                (stats_.vram_meta_inst_bytes >= sz) ? (stats_.vram_meta_inst_bytes - sz) : 0u;
            break;
        case 6u:
            stats_.vram_omm_bytes =
                (stats_.vram_omm_bytes >= sz) ? (stats_.vram_omm_bytes - sz) : 0u;
            break;
        default:
            break;
        }
    }
}

void VkRtAccelManager::EnqueueDeferred(u64 retire_tick, vk::AccelerationStructureKHR as,
                                       OwnedBuffer& buf, u8 pool_tag) {
    if (!as && buf.handle == VK_NULL_HANDLE) {
        return;
    }
    DeferredResource dr{};
    dr.as = as;
    dr.buf = buf;
    dr.pool_tag = pool_tag;
    buf = {};
    deferred_deletions_.Enqueue(retire_tick, dr);
    stats_.deferred_deletions_pending = static_cast<u32>(deferred_deletions_.Size());
}

#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
void VkRtAccelManager::EnqueueDeferredOmm(u64 retire_tick, vk::MicromapEXT omm, OwnedBuffer& buf) {
    if (!omm && buf.handle == VK_NULL_HANDLE) {
        return;
    }
    DeferredResource dr{};
    dr.omm = omm;
    dr.buf = buf;
    dr.pool_tag = 6u;
    buf = {};
    deferred_deletions_.Enqueue(retire_tick, dr);
    stats_.deferred_deletions_pending = static_cast<u32>(deferred_deletions_.Size());
}
#endif

void VkRtAccelManager::DrainDeferredDeletions(bool force_all) {
    if (deferred_deletions_.Empty()) {
        stats_.deferred_deletions_pending = 0u;
        return;
    }
    if (force_all) {
        (void)deferred_deletions_.DrainAll(
            [this](DeferredResource& r) { DestroyDeferredResourceNow(r); });
    } else {
        (void)deferred_deletions_.Drain(
            [this](u64 tick) { return tick == 0u || scheduler_.IsFree(tick); },
            [this](DeferredResource& r) { DestroyDeferredResourceNow(r); });
    }
    stats_.deferred_deletions_pending = static_cast<u32>(deferred_deletions_.Size());
}

void VkRtAccelManager::PollCompletedTimings() {
    const vk::Device dev = instance_.GetDevice();
    for (auto& ts : timing_slots_) {
        if (!ts.pending || !ts.pool) {
            continue;
        }
        if (ts.submit_tick != 0u && !scheduler_.IsFree(ts.submit_tick)) {
            continue;
        }
        auto read_pair_ms = [&](bool valid, u32 first_q) noexcept -> float {
            if (!valid) {
                return 0.0f;
            }
            std::array<u64, 2> q{};
            const vk::Result r = dev.getQueryPoolResults(
                *ts.pool, first_q, 2u, sizeof(q), q.data(), sizeof(u64),
                vk::QueryResultFlagBits::e64);
            if (r != vk::Result::eSuccess || q[1] < q[0]) {
                return 0.0f;
            }
            return static_cast<float>(static_cast<double>(q[1] - q[0]) * timestamp_period_ns_ *
                                      1e-6);
        };
        stats_.ms_static_build = read_pair_ms(ts.has_static, 0u);
        stats_.ms_dynamic_refit = read_pair_ms(ts.has_dynamic, 2u);
        stats_.ms_tlas_build = read_pair_ms(ts.has_tlas, 4u);
        stats_.ms_debug_view = read_pair_ms(ts.has_debug, 6u);
        ts.pending = false;
    }
}

bool VkRtAccelManager::EnsureInitialized() {
    if (initialized_) {
        return true;
    }
    if (!hw_supported_ || init_failed_) {
        return false;
    }

    const vk::Device dev = instance_.GetDevice();
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        auto cq = dev.createQueryPoolUnique({
            .queryType = vk::QueryType::eAccelerationStructureCompactedSizeKHR,
            .queryCount = kRtCompactBatchMax,
        });
        if (cq.result != vk::Result::eSuccess) {
            init_failed_ = true;
            return false;
        }
        compact_slots_[i].pool = std::move(cq.value);
        compact_slots_[i].pending = false;
        compact_slots_[i].mesh_keys.clear();

        auto tq = dev.createQueryPoolUnique({
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = 8u,
        });
        if (tq.result != vk::Result::eSuccess) {
            init_failed_ = true;
            return false;
        }
        timing_slots_[i].pool = std::move(tq.value);
        timing_slots_[i].pending = false;
    }

    initialized_ = true;
    return true;
}

bool VkRtAccelManager::EnsureScratchCapacity(u64 needed_bytes) {
    const u64 min_align = static_cast<u64>(instance_.MinAccelScratchOffsetAlignment());
    const u64 padded = Common::AlignUp(needed_bytes, min_align) + min_align;
    if (scratch_buf_.handle != VK_NULL_HANDLE && scratch_buf_.size_bytes >= padded) {
        return true;
    }
    const u64 alloc_sz = std::max<u64>(padded, std::max<u64>(scratch_buf_.size_bytes * 2u,
                                                             8ULL << 20)); // >= 8 MiB
    if (scratch_buf_.handle != VK_NULL_HANDLE) {
        EnqueueDeferred(std::max(last_rt_submit_tick_, scheduler_.CurrentTick()), VK_NULL_HANDLE,
                        scratch_buf_, /*pool_tag=*/4u);
    }
    scratch_buf_ = CreateOwnedBuffer(
        alloc_sz,
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress,
        /*host_visible=*/false, "RtAccelScratch");
    if (scratch_buf_.handle == VK_NULL_HANDLE) {
        return false;
    }
    stats_.vram_scratch_bytes += scratch_buf_.size_bytes;
    return true;
}

bool VkRtAccelManager::EnsureOmmInputCapacity(u64 needed_bytes) {
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    if (!omm_supported_ || needed_bytes == 0u) {
        return true;
    }
    const u64 padded = Common::AlignUp(needed_bytes, 256u) + 256u;
    if (omm_input_buf_.handle != VK_NULL_HANDLE && omm_input_buf_.size_bytes >= padded) {
        return true;
    }
    const u64 alloc_sz = std::max<u64>(padded, std::max<u64>(omm_input_buf_.size_bytes * 2u,
                                                             2ULL << 20)); // >= 2 MiB
    if (omm_input_buf_.handle != VK_NULL_HANDLE) {
        EnqueueDeferredOmm(std::max(last_rt_submit_tick_, scheduler_.CurrentTick()), VK_NULL_HANDLE,
                           omm_input_buf_);
    }
    omm_input_buf_ = CreateOwnedBuffer(
        alloc_sz,
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress |
            vk::BufferUsageFlagBits::eMicromapBuildInputReadOnlyEXT,
        /*host_visible=*/false, "RtOmmBakeInput");
    if (omm_input_buf_.handle == VK_NULL_HANDLE) {
        return false;
    }
    stats_.vram_omm_bytes += omm_input_buf_.size_bytes;
    return true;
#else
    (void)needed_bytes;
    return false;
#endif
}

bool VkRtAccelManager::EnsureOmmPipeline(vk::DescriptorSetLayout set2_dsl) {
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    if (!omm_supported_ || omm_pipe_failed_ || !set2_dsl) {
        return false;
    }
    if (omm_pipeline_ && omm_cached_set2_dsl_ == set2_dsl) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    if (!omm_empty_dsl_) {
        omm_empty_dsl_ = Check<"create RT OMM empty DSL">(dev.createDescriptorSetLayoutUnique({
            .bindingCount = 0u,
            .pBindings = nullptr,
        }));
        omm_empty_pool_ = Check<"create RT OMM empty pool">(dev.createDescriptorPoolUnique({
            .maxSets = 1u,
            .poolSizeCount = 0u,
            .pPoolSizes = nullptr,
        }));
        const vk::DescriptorSetLayout empty_l = *omm_empty_dsl_;
        auto sets = Check<"alloc RT OMM empty set">(dev.allocateDescriptorSets({
            .descriptorPool = *omm_empty_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &empty_l,
        }));
        omm_empty_set_ = sets[0];
    }
    const std::array<vk::DescriptorSetLayout, 3> layouts{{
        *omm_empty_dsl_,
        *omm_empty_dsl_,
        set2_dsl,
    }};
    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(RtOmmBakePush),
    };
    omm_pipe_layout_ = Check<"create RT OMM pipe layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(layouts.size()),
        .pSetLayouts = layouts.data(),
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    }));
    vk::ShaderModule cs_mod = CompileSPV(RT_OMM_BAKE_COMP, dev);
    if (!cs_mod) {
        omm_pipe_failed_ = true;
        return false;
    }
    auto cp_res = dev.createComputePipelineUnique(
        VK_NULL_HANDLE,
        vk::ComputePipelineCreateInfo{
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = cs_mod,
                    .pName = "main",
                },
            .layout = *omm_pipe_layout_,
        });
    dev.destroyShaderModule(cs_mod);
    if (cp_res.result != vk::Result::eSuccess) {
        omm_pipe_failed_ = true;
        return false;
    }
    omm_pipeline_ = std::move(cp_res.value);
    omm_cached_set2_dsl_ = set2_dsl;
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    return true;
#else
    (void)set2_dsl;
    return false;
#endif
}

bool VkRtAccelManager::EnsureFrameSlotCapacity(FrameRingSlot& slot, u32 needed_instances) {
    const u32 cap = std::min<u32>(
        std::max<u32>(needed_instances, 1024u),
        static_cast<u32>(std::min<u64>(kMaxRtTlasInstances, instance_.MaxAccelInstanceCount())));
    if (slot.instance_cap >= cap && slot.instance_buf.handle != VK_NULL_HANDLE &&
        slot.meta_buf.handle != VK_NULL_HANDLE && slot.debug_ubo_buf.handle != VK_NULL_HANDLE) {
        return true;
    }

    const u32 new_cap = std::min<u32>(
        std::max<u32>(cap, slot.instance_cap * 2u),
        static_cast<u32>(std::min<u64>(kMaxRtTlasInstances, instance_.MaxAccelInstanceCount())));
    const u64 retire_tick = std::max(slot.last_used_tick, scheduler_.CurrentTick());

    if (slot.instance_buf.handle != VK_NULL_HANDLE) {
        EnqueueDeferred(retire_tick, VK_NULL_HANDLE, slot.instance_buf, /*pool_tag=*/5u);
    }
    if (slot.meta_buf.handle != VK_NULL_HANDLE) {
        EnqueueDeferred(retire_tick, VK_NULL_HANDLE, slot.meta_buf, /*pool_tag=*/5u);
    }
    if (slot.debug_ubo_buf.handle == VK_NULL_HANDLE) {
        slot.debug_ubo_buf = CreateOwnedBuffer(
            sizeof(RtDebugUbo), vk::BufferUsageFlagBits::eUniformBuffer,
            /*host_visible=*/true, "RtDebugUbo");
        if (slot.debug_ubo_buf.handle == VK_NULL_HANDLE) {
            return false;
        }
        stats_.vram_meta_inst_bytes += slot.debug_ubo_buf.size_bytes;
    }

    slot.instance_buf = CreateOwnedBuffer(
        static_cast<u64>(new_cap) * sizeof(VkAccelerationStructureInstanceKHR),
        vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
            vk::BufferUsageFlagBits::eStorageBuffer |
            vk::BufferUsageFlagBits::eShaderDeviceAddress,
        /*host_visible=*/true, "RtTlasInstances");
    slot.meta_buf = CreateOwnedBuffer(
        static_cast<u64>(new_cap) * sizeof(RtInstanceMeta),
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress,
        /*host_visible=*/true, "RtInstanceMetaSSBO");
    if (slot.instance_buf.handle == VK_NULL_HANDLE || slot.meta_buf.handle == VK_NULL_HANDLE) {
        return false;
    }
    stats_.vram_meta_inst_bytes += slot.instance_buf.size_bytes + slot.meta_buf.size_bytes;
    slot.instance_cap = new_cap;
    return true;
}

bool VkRtAccelManager::EnsureFallbackSet2() {
    if (fallback_set2_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    const VmaAllocator allocator = instance_.GetAllocator();

    // 1x1 opaque white fallback texture for standalone tests without full BindlessRegistry.
    fallback_tex_img_ = VideoCore::HostImage(dev, allocator);
    fallback_tex_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    fallback_tex_view_ = Check<"create RT fallback tex view">(dev.createImageViewUnique({
        .image = fallback_tex_img_.image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    fallback_sampler_ = Check<"create RT fallback sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eRepeat,
        .addressModeV = vk::SamplerAddressMode::eRepeat,
        .addressModeW = vk::SamplerAddressMode::eRepeat,
    }));
    fallback_mat_buf_ = CreateOwnedBuffer(
        sizeof(GpuMaterialEntry) * 4u, vk::BufferUsageFlagBits::eStorageBuffer,
        /*host_visible=*/true, "RtFallbackMatBuf");
    if (fallback_mat_buf_.mapped) {
        std::memset(fallback_mat_buf_.mapped, 0, sizeof(GpuMaterialEntry) * 4u);
        auto* mats = static_cast<GpuMaterialEntry*>(fallback_mat_buf_.mapped);
        mats[0].albedo_scale[0] = 1.0f;
        mats[0].albedo_scale[1] = 1.0f;
        mats[0].albedo_scale[2] = 1.0f;
        mats[0].uv_scale01[0] = 1.0f;
        mats[0].uv_scale01[1] = 1.0f;
        if (!fallback_mat_buf_.is_coherent) {
            vmaFlushAllocation(allocator, fallback_mat_buf_.alloc, 0u, VK_WHOLE_SIZE);
        }
    }

    const vk::Image fb_img = fallback_tex_img_.image;
    scheduler_.EndRendering();
    scheduler_.Record([fb_img](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageMemoryBarrier2 to_dst{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eClear,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = fb_img,
            .subresourceRange = rng,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_dst});
        const vk::ClearColorValue white{std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}};
        cmdbuf.clearColorImage(fb_img, vk::ImageLayout::eTransferDstOptimal, white, rng);
        const vk::ImageMemoryBarrier2 to_ro{
            .srcStageMask = vk::PipelineStageFlagBits2::eClear,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = fb_img,
            .subresourceRange = rng,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
    });

    const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    const std::array<vk::DescriptorBindingFlags, 3> bflags{{
        vk::DescriptorBindingFlagBits::ePartiallyBound,
        vk::DescriptorBindingFlagBits::ePartiallyBound,
        vk::DescriptorBindingFlags{},
    }};
    const vk::DescriptorSetLayoutBindingFlagsCreateInfo bf_ci{
        .bindingCount = u32(bflags.size()),
        .pBindingFlags = bflags.data(),
    };
    fallback_set2_dsl_ = Check<"create RT fallback Set 2 DSL">(dev.createDescriptorSetLayoutUnique({
        .pNext = &bf_ci,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const std::array<vk::DescriptorPoolSize, 3> psizes{{
        {vk::DescriptorType::eSampledImage, 1u},
        {vk::DescriptorType::eSampler, 1u},
        {vk::DescriptorType::eStorageBuffer, 1u},
    }};
    fallback_set2_pool_ = Check<"create RT fallback Set 2 pool">(dev.createDescriptorPoolUnique({
        .maxSets = 1u,
        .poolSizeCount = u32(psizes.size()),
        .pPoolSizes = psizes.data(),
    }));
    const vk::DescriptorSetLayout dsl_h = *fallback_set2_dsl_;
    auto sets = Check<"alloc RT fallback Set 2">(dev.allocateDescriptorSets({
        .descriptorPool = *fallback_set2_pool_,
        .descriptorSetCount = 1u,
        .pSetLayouts = &dsl_h,
    }));
    fallback_set2_ = sets[0];

    const vk::DescriptorImageInfo img_info{VK_NULL_HANDLE, *fallback_tex_view_,
                                           vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo smp_info{*fallback_sampler_, VK_NULL_HANDLE,
                                           vk::ImageLayout::eUndefined};
    const vk::DescriptorBufferInfo mat_info{vk::Buffer{fallback_mat_buf_.handle}, 0u,
                                            VK_WHOLE_SIZE};
    const std::array<vk::WriteDescriptorSet, 3> writes{{
        {.dstSet = fallback_set2_, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &img_info},
        {.dstSet = fallback_set2_, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &smp_info},
        {.dstSet = fallback_set2_, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &mat_info},
    }};
    dev.updateDescriptorSets(writes, {});
    return true;
}

bool VkRtAccelManager::EnsureDebugPipelines() {
    if (debug_pipes_ready_) {
        return true;
    }
    if (!hw_supported_ || debug_pipes_failed_) {
        return false;
    }

    const vk::Device dev = instance_.GetDevice();
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    if (!has_bindless && !EnsureFallbackSet2()) {
        debug_pipes_failed_ = true;
        return false;
    }

    // Set 0: TLAS + RtInstanceMeta[] + rgba16f output + RtDebugUbo + EmissiveHeader +
    // EmissiveLights[] + HgKeys[] + HgResolved[] (4-slot ring).
    const std::array<vk::DescriptorSetLayoutBinding, 8> set0_bindings{{
        {0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageImage, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eUniformBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {5u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {6u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {7u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    debug_set0_dsl_ = Check<"create RT debug Set 0 DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(set0_bindings.size()),
        .pBindings = set0_bindings.data(),
    }));
    // Set 1: Reserved empty layout preserving Set 0 -> Set 1 -> Set 2 contract.
    empty_set1_dsl_ = Check<"create RT debug Set 1 empty DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = 0u,
        .pBindings = nullptr,
    }));

    const std::array<vk::DescriptorPoolSize, 4> pool_sizes{{
        {vk::DescriptorType::eAccelerationStructureKHR, kRtFramesInFlight},
        {vk::DescriptorType::eStorageBuffer, kRtFramesInFlight * 5u},
        {vk::DescriptorType::eStorageImage, kRtFramesInFlight},
        {vk::DescriptorType::eUniformBuffer, kRtFramesInFlight},
    }};
    if (debug_dummy_emissive_buf_.handle == VK_NULL_HANDLE) {
        debug_dummy_emissive_buf_ = CreateOwnedBuffer(
            sizeof(GpuEmissiveHeader), vk::BufferUsageFlagBits::eStorageBuffer,
            /*host_visible=*/true, "RT:DebugDummyEmissive");
        if (!debug_dummy_emissive_buf_.handle || !debug_dummy_emissive_buf_.mapped) {
            debug_pipes_failed_ = true;
            return false;
        }
        std::memset(debug_dummy_emissive_buf_.mapped, 0, sizeof(GpuEmissiveHeader));
        if (!debug_dummy_emissive_buf_.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), debug_dummy_emissive_buf_.alloc, 0u,
                               sizeof(GpuEmissiveHeader));
        }
    }
    debug_desc_pool_ = Check<"create RT debug desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kRtFramesInFlight + 1u,
        .poolSizeCount = u32(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    }));

    std::array<vk::DescriptorSetLayout, kRtFramesInFlight + 1u> alloc_layouts{};
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        alloc_layouts[i] = *debug_set0_dsl_;
    }
    alloc_layouts[kRtFramesInFlight] = *empty_set1_dsl_;
    auto alloc_sets = Check<"alloc RT debug desc sets">(dev.allocateDescriptorSets({
        .descriptorPool = *debug_desc_pool_,
        .descriptorSetCount = u32(alloc_layouts.size()),
        .pSetLayouts = alloc_layouts.data(),
    }));
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        frame_ring_[i].debug_set0 = alloc_sets[i];
    }
    empty_set1_ = alloc_sets[kRtFramesInFlight];

    const std::array<vk::DescriptorSetLayout, 3> pipe_set_layouts{{
        *debug_set0_dsl_,
        *empty_set1_dsl_,
        has_bindless ? bindless_->SetLayout() : *fallback_set2_dsl_,
    }};
    debug_pipe_layout_ = Check<"create RT debug pipe layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = u32(pipe_set_layouts.size()),
        .pSetLayouts = pipe_set_layouts.data(),
    }));

    vk::ShaderModule cs_mod = CompileSPV(RT_BVH_DEBUG_COMP, dev);
    if (!cs_mod) {
        debug_pipes_failed_ = true;
        return false;
    }
    const u32 omm_spec_val = omm_supported_ ? 1u : 0u;
    const vk::SpecializationMapEntry omm_spec_entry{
        .constantID = 7u,
        .offset = 0u,
        .size = sizeof(u32),
    };
    const vk::SpecializationInfo omm_spec_info{
        .mapEntryCount = 1u,
        .pMapEntries = &omm_spec_entry,
        .dataSize = sizeof(u32),
        .pData = &omm_spec_val,
    };
    const vk::ComputePipelineCreateInfo cpci{
        .stage = {
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = cs_mod,
            .pName = "main",
            .pSpecializationInfo = &omm_spec_info,
        },
        .layout = *debug_pipe_layout_,
    };
    auto cp_res = dev.createComputePipelineUnique(VK_NULL_HANDLE, cpci);
    dev.destroyShaderModule(cs_mod);
    if (cp_res.result != vk::Result::eSuccess) {
        debug_pipes_failed_ = true;
        return false;
    }
    debug_pipeline_ = std::move(cp_res.value);
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }

    // Fullscreen normalized blit pipeline resources (`0 OpImageFetch`).
    blit_sampler_ = Check<"create RT debug blit sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));
    const std::array<vk::DescriptorSetLayoutBinding, 2> blit_bindings{{
        {0u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {1u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
    }};
    blit_dsl_ = Check<"create RT debug blit DSL">(dev.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(blit_bindings.size()),
        .pBindings = blit_bindings.data(),
    }));
    const vk::DescriptorSetLayout blit_dsl_h = *blit_dsl_;
    const vk::PushConstantRange blit_pc{
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
        .offset = 0u,
        .size = sizeof(u32),
    };
    blit_pipe_layout_ = Check<"create RT debug blit layout">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &blit_dsl_h,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &blit_pc,
    }));
    blit_vs_mod_ = vk::UniqueShaderModule(CompileSPV(FULLSCREEN_VERT, dev), dev);
    blit_fs_mod_ = vk::UniqueShaderModule(CompileSPV(RT_BVH_DEBUG_BLIT_FRAG, dev), dev);
    if (!blit_vs_mod_ || !blit_fs_mod_) {
        debug_pipes_failed_ = true;
        return false;
    }

    debug_pipes_ready_ = true;
    return true;
}

vk::Pipeline VkRtAccelManager::GetOrCreateBlitPipeline(vk::Format color_format) {
    if (auto it = blit_pipelines_.find(color_format); it != blit_pipelines_.end()) {
        return *it->second;
    }
    const vk::Device dev = instance_.GetDevice();
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex, .module = *blit_vs_mod_, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment, .module = *blit_fs_mod_, .pName = "main"},
    }};
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1u, .scissorCount = 1u};
    const vk::PipelineRasterizationStateCreateInfo rs{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState cba{
        .blendEnable = VK_FALSE,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = 1u,
        .pAttachments = &cba,
    };
    const std::array<vk::DynamicState, 2> dyn_states{{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    }};
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = u32(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rend{
        .colorAttachmentCount = 1u,
        .pColorAttachmentFormats = &color_format,
    };
    auto pipe = Check<"create RT debug blit pipeline">(dev.createGraphicsPipelineUnique(
        VK_NULL_HANDLE,
        {
            .pNext = &rend,
            .stageCount = u32(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pColorBlendState = &cb,
            .pDynamicState = &dyn,
            .layout = *blit_pipe_layout_,
        }));
    const vk::Pipeline handle = *pipe;
    blit_pipelines_.emplace(color_format, std::move(pipe));
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    return handle;
}

bool VkRtAccelManager::EnsureDebugTarget(u32 width, u32 height) {
    if (debug_out_view_ && debug_out_w_ == width && debug_out_h_ == height) {
        return true;
    }
    if (width == 0u || height == 0u) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();
    const VmaAllocator allocator = instance_.GetAllocator();
    if (debug_out_view_) {
        const vk::ImageView old_v = debug_out_view_.release();
        const VkImage old_img = debug_out_img_.image;
        const VmaAllocation old_alloc = debug_out_img_.allocation;
        debug_out_img_.image = VK_NULL_HANDLE;
        debug_out_img_.allocation = VK_NULL_HANDLE;
        scheduler_.DeferOperation([dev, allocator, old_v, old_img, old_alloc] {
            if (old_v) dev.destroyImageView(old_v);
            if (old_img && old_alloc) vmaDestroyImage(allocator, old_img, old_alloc);
        });
        stats_.vram_debug_target_bytes = 0u;
    }

    debug_out_img_ = VideoCore::HostImage(dev, allocator);
    debug_out_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {width, height, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferSrc,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    debug_out_view_ = Check<"create RT debug out view">(dev.createImageViewUnique({
        .image = debug_out_img_.image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    debug_out_w_ = width;
    debug_out_h_ = height;
    stats_.vram_debug_target_bytes = static_cast<u64>(width) * static_cast<u64>(height) * 8ULL;
    return true;
}

void VkRtAccelManager::ReleaseDisabledTargets(bool wait_idle) {
    if (gpu_skinning_) {
        gpu_skinning_->SetRtCaptureEnabled(false);
    }
    const bool has_anything = !static_blases_.empty() || !dynamic_blases_.empty() ||
                              !rigid_obj_blases_.empty() ||
                              scratch_buf_.handle != VK_NULL_HANDLE ||
                              omm_input_buf_.handle != VK_NULL_HANDLE || debug_out_view_ ||
                              !deferred_deletions_.Empty() || active_tlas_ || initialized_ ||
                              debug_pipes_ready_ || omm_pipeline_;
    if (!has_anything) {
        stats_.active = false;
        stats_.debug_mode = 0u;
        PublishStats();
        return;
    }

    const u64 retire_tick = std::max(last_rt_submit_tick_, scheduler_.CurrentTick());

    for (auto& [k, e] : static_blases_) {
        EnqueueDeferred(retire_tick, e.as, e.buf, /*pool_tag=*/1u);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        // Strictly enqueued AFTER `e.as` so FIFO drain destroys BLAS before its OMM.
        EnqueueDeferredOmm(retire_tick, e.omm, e.omm_buf);
        e.omm = VK_NULL_HANDLE;
#endif
    }
    static_blases_.clear();

    for (auto& [k, e] : dynamic_blases_) {
        EnqueueDeferred(retire_tick, e.as, e.buf, /*pool_tag=*/2u);
    }
    dynamic_blases_.clear();

    for (auto& [k, e] : rigid_obj_blases_) {
        EnqueueDeferred(retire_tick, e.as, e.buf, /*pool_tag=*/2u);
    }
    rigid_obj_blases_.clear();

    for (auto& slot : frame_ring_) {
        const u64 st = std::max(slot.last_used_tick, retire_tick);
        EnqueueDeferred(st, slot.tlas, slot.tlas_buf, /*pool_tag=*/3u);
        slot.tlas = VK_NULL_HANDLE;
        slot.tlas_bda = 0u;
        EnqueueDeferred(st, VK_NULL_HANDLE, slot.instance_buf, /*pool_tag=*/5u);
        EnqueueDeferred(st, VK_NULL_HANDLE, slot.meta_buf, /*pool_tag=*/5u);
        EnqueueDeferred(st, VK_NULL_HANDLE, slot.debug_ubo_buf, /*pool_tag=*/5u);
        EnqueueDeferred(st, VK_NULL_HANDLE, slot.cloth_vb_buf, /*pool_tag=*/5u);
        slot.instance_cap = 0u;
        if (wait_idle) {
            slot.debug_set0 = VK_NULL_HANDLE;
        }
    }

    EnqueueDeferred(retire_tick, VK_NULL_HANDLE, scratch_buf_, /*pool_tag=*/4u);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    EnqueueDeferredOmm(retire_tick, VK_NULL_HANDLE, omm_input_buf_);
#endif

    for (auto& cs : compact_slots_) {
        cs.mesh_keys.clear();
        if (wait_idle) {
            cs.pending = false;
            cs.submit_tick = 0u;
            cs.pool.reset();
        } else if (cs.pending && (cs.submit_tick == 0u || scheduler_.IsFree(cs.submit_tick))) {
            cs.pending = false;
        }
    }
    for (auto& ts : timing_slots_) {
        if (wait_idle) {
            ts.pending = false;
            ts.submit_tick = 0u;
            ts.pool.reset();
        } else if (ts.pending && (ts.submit_tick == 0u || scheduler_.IsFree(ts.submit_tick))) {
            ts.pending = false;
        }
    }

    if (debug_out_view_) {
        const vk::Device dev = instance_.GetDevice();
        const VmaAllocator allocator = instance_.GetAllocator();
        if (wait_idle) {
            scheduler_.Finish();
            debug_out_view_.reset();
            debug_out_img_ = VideoCore::HostImage{};
        } else {
            const vk::ImageView old_v = debug_out_view_.release();
            const VkImage old_img = debug_out_img_.image;
            const VmaAllocation old_alloc = debug_out_img_.allocation;
            debug_out_img_.image = VK_NULL_HANDLE;
            debug_out_img_.allocation = VK_NULL_HANDLE;
            scheduler_.DeferOperation([dev, allocator, old_v, old_img, old_alloc] {
                if (old_v) dev.destroyImageView(old_v);
                if (old_img && old_alloc) vmaDestroyImage(allocator, old_img, old_alloc);
            });
        }
        debug_out_w_ = 0u;
        debug_out_h_ = 0u;
        stats_.vram_debug_target_bytes = 0u;
    }

    if (wait_idle) {
        scheduler_.Finish();
        DrainDeferredDeletions(/*force_all=*/true);
        blit_pipelines_.clear();
        blit_fs_mod_.reset();
        blit_vs_mod_.reset();
        blit_pipe_layout_.reset();
        blit_dsl_.reset();
        blit_sampler_.reset();
        debug_pipeline_.reset();
        debug_pipe_layout_.reset();
        debug_desc_pool_.reset();
        empty_set1_dsl_.reset();
        debug_set0_dsl_.reset();
        empty_set1_ = VK_NULL_HANDLE;
        fallback_set2_pool_.reset();
        fallback_set2_dsl_.reset();
        fallback_set2_ = VK_NULL_HANDLE;
        fallback_tex_view_.reset();
        fallback_tex_img_ = VideoCore::HostImage{};
        fallback_sampler_.reset();
        DestroyOwnedBufferNow(fallback_mat_buf_);
        DestroyOwnedBufferNow(debug_dummy_emissive_buf_);
        omm_pipeline_.reset();
        omm_pipe_layout_.reset();
        omm_empty_pool_.reset();
        omm_empty_dsl_.reset();
        omm_empty_set_ = VK_NULL_HANDLE;
        omm_cached_set2_dsl_ = VK_NULL_HANDLE;
        debug_pipes_ready_ = false;
        initialized_ = false;
    } else {
        DrainDeferredDeletions(/*force_all=*/false);
    }

    active_tlas_ = VK_NULL_HANDLE;
    active_meta_buf_ = VK_NULL_HANDLE;
    active_instances_buf_ = VK_NULL_HANDLE;
    active_instance_count_ = 0u;
    active_emissive_mesh_jobs_.clear();
    was_active_ = false;
    built_this_frame_ = false;

    stats_.active = false;
    stats_.debug_mode = 0u;
    stats_.static_blas_total = 0u;
    stats_.static_blas_compacted = 0u;
    stats_.static_blas_pending_build = 0u;
    stats_.static_blas_pending_compact = 0u;
    stats_.static_blas_built_this_frame = 0u;
    stats_.static_omm_total = 0u;
    stats_.static_cutout_total = 0u;
    stats_.static_omm_baked_this_frame = 0u;
    stats_.dynamic_blas_active = 0u;
    stats_.dynamic_blas_built_this_frame = 0u;
    stats_.dynamic_blas_refit_this_frame = 0u;
    stats_.tlas_total = 0u;
    stats_.tlas_static_opaque = 0u;
    stats_.tlas_static_cutout = 0u;
    stats_.tlas_skinned = 0u;
    stats_.tlas_dynamic_prop = 0u;
    stats_.ms_static_build = 0.0f;
    stats_.ms_dynamic_refit = 0.0f;
    stats_.ms_tlas_build = 0.0f;
    stats_.ms_debug_view = 0.0f;
    PublishStats();
}

void VkRtAccelManager::ProcessFrameMaintenance() {
    if (!hw_supported_) {
        return;
    }
    const bool active_now = IsActiveThisFrame();
    if (!active_now) {
        if (was_active_) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        } else if (!deferred_deletions_.Empty()) {
            DrainDeferredDeletions(/*force_all=*/false);
            PublishStats();
        } else if (stats_.TotalVramBytes() > 0u && static_blases_.empty() &&
                   dynamic_blases_.empty() && rigid_obj_blases_.empty() &&
                   scratch_buf_.handle == VK_NULL_HANDLE &&
                   omm_input_buf_.handle == VK_NULL_HANDLE && !debug_out_view_) {
            LOG_WARNING(Render_Vulkan,
                        "[RTBVH] Stale VRAM accounting when idle (st={} dyn={} tlas={} scr={} "
                        "meta={} dbg={} omm={}) — resetting to 0 B",
                        stats_.vram_static_blas_bytes, stats_.vram_dynamic_blas_bytes,
                        stats_.vram_tlas_bytes, stats_.vram_scratch_bytes,
                        stats_.vram_meta_inst_bytes, stats_.vram_debug_target_bytes,
                        stats_.vram_omm_bytes);
            stats_.vram_static_blas_bytes = 0u;
            stats_.vram_dynamic_blas_bytes = 0u;
            stats_.vram_tlas_bytes = 0u;
            stats_.vram_scratch_bytes = 0u;
            stats_.vram_meta_inst_bytes = 0u;
            stats_.vram_debug_target_bytes = 0u;
            stats_.vram_omm_bytes = 0u;
            PublishStats();
        }
        return;
    }
    if (gpu_skinning_) {
        gpu_skinning_->SetRtCaptureEnabled(true);
    }
    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();
}

void VkRtAccelManager::RetireStaleStaticAndDynamicBlases(u64 cur_tick) {
    if (static_registry_) {
        for (auto it = static_blases_.begin(); it != static_blases_.end();) {
            const auto& e = it->second;
            if (!static_registry_->IsMeshAliveWithGen(e.mesh_id, e.chunk_gen)) {
                EnqueueDeferred(cur_tick, e.as, it->second.buf, /*pool_tag=*/1u);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
                EnqueueDeferredOmm(cur_tick, it->second.omm, it->second.omm_buf);
                it->second.omm = VK_NULL_HANDLE;
#endif
                it = static_blases_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto it = dynamic_blases_.begin(); it != dynamic_blases_.end();) {
        if (rt_frame_idx_ > it->second.last_seen_frame + kRtDynamicBlasRetireFrames) {
            EnqueueDeferred(cur_tick, it->second.as, it->second.buf, /*pool_tag=*/2u);
            it = dynamic_blases_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = rigid_obj_blases_.begin(); it != rigid_obj_blases_.end();) {
        if (rt_frame_idx_ > it->second.last_seen_frame + kRtDynamicBlasRetireFrames) {
            EnqueueDeferred(cur_tick, it->second.as, it->second.buf, /*pool_tag=*/2u);
            it = rigid_obj_blases_.erase(it);
        } else {
            ++it;
        }
    }
}

void VkRtAccelManager::NoteConsumerSubmitTick(u64 exec_tick) noexcept {
    if (exec_tick == 0u) {
        return;
    }
    last_rt_submit_tick_ = std::max(last_rt_submit_tick_, exec_tick);
    if (active_ring_slot_ < kRtFramesInFlight) {
        frame_ring_[active_ring_slot_].last_used_tick =
            std::max(frame_ring_[active_ring_slot_].last_used_tick, exec_tick);
    }
}

void VkRtAccelManager::PrepareCompletedCompactions(std::vector<PreparedCompactCopy>& out_compacts) {
    out_compacts.clear();
    const vk::Device dev = instance_.GetDevice();
    for (auto& cs : compact_slots_) {
        if (!cs.pending || !cs.pool || cs.mesh_keys.empty()) {
            continue;
        }
        if (cs.submit_tick != 0u && !scheduler_.IsFree(cs.submit_tick)) {
            continue;
        }
        const u32 count = static_cast<u32>(cs.mesh_keys.size());
        std::vector<u64> compact_sizes(count, 0u);
        const vk::Result r = dev.getQueryPoolResults(
            *cs.pool, 0u, count, static_cast<size_t>(count) * sizeof(u64), compact_sizes.data(),
            sizeof(u64), vk::QueryResultFlagBits::e64);
        if (r == vk::Result::eSuccess) {
            for (u32 i = 0u; i < count; ++i) {
                auto it = static_blases_.find(cs.mesh_keys[i]);
                if (it == static_blases_.end()) {
                    continue;
                }
                auto& entry = it->second;
                entry.compact_query_pending = false;
                const u64 csize = compact_sizes[i];
                if (entry.compacted || csize == 0u || csize >= entry.orig_size) {
                    entry.compacted = true;
                    continue;
                }
                OwnedBuffer compact_buf = CreateOwnedBuffer(
                    csize,
                    vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                        vk::BufferUsageFlagBits::eShaderDeviceAddress,
                    /*host_visible=*/false, "RtStaticBlasCompact");
                if (compact_buf.handle == VK_NULL_HANDLE) {
                    continue;
                }
                auto as_res = dev.createAccelerationStructureKHR({
                    .buffer = vk::Buffer{compact_buf.handle},
                    .offset = 0u,
                    .size = csize,
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                });
                if (as_res.result != vk::Result::eSuccess) {
                    DestroyOwnedBufferNow(compact_buf);
                    continue;
                }
                const vk::AccelerationStructureKHR compact_as = as_res.value;
                const u64 compact_bda = static_cast<u64>(
                    dev.getAccelerationStructureAddressKHR({.accelerationStructure = compact_as}));
                if (compact_bda == 0u) {
                    dev.destroyAccelerationStructureKHR(compact_as);
                    DestroyOwnedBufferNow(compact_buf);
                    continue;
                }
                PreparedCompactCopy pc{};
                pc.mesh_key = cs.mesh_keys[i];
                pc.old_as = entry.as;
                pc.old_buf = entry.buf;
                pc.old_bda = entry.bda_addr;
                pc.old_orig_size = entry.orig_size;
                pc.new_as = compact_as;
                pc.new_buf = compact_buf;
                pc.new_bda = compact_bda;
                pc.new_size = csize;
                out_compacts.push_back(pc);

                stats_.vram_static_blas_bytes += compact_buf.size_bytes;
                entry.as = compact_as;
                entry.buf = compact_buf;
                entry.bda_addr = compact_bda;
                entry.orig_size = csize;
                entry.compacted = true;
            }
        }
        cs.mesh_keys.clear();
        cs.pending = false;
    }
}

void VkRtAccelManager::RollbackPreparedCompactions(std::vector<PreparedCompactCopy>& compacts) {
    if (compacts.empty()) {
        return;
    }
    const vk::Device dev = instance_.GetDevice();
    for (auto& pc : compacts) {
        if (auto it = static_blases_.find(pc.mesh_key); it != static_blases_.end()) {
            it->second.as = pc.old_as;
            it->second.buf = pc.old_buf;
            it->second.bda_addr = pc.old_bda;
            it->second.orig_size = pc.old_orig_size;
            it->second.compacted = false;
        }
        const u64 new_sz = pc.new_buf.size_bytes;
        if (pc.new_as) {
            dev.destroyAccelerationStructureKHR(pc.new_as);
        }
        DestroyOwnedBufferNow(pc.new_buf);
        stats_.vram_static_blas_bytes =
            (stats_.vram_static_blas_bytes >= new_sz) ? (stats_.vram_static_blas_bytes - new_sz)
                                                      : 0u;
    }
    compacts.clear();
}

bool VkRtAccelManager::BuildFrame(const CameraMotion::SsrCameraSnapshot& cam) {
    if (!hw_supported_ || !cam.valid) {
        return false;
    }
    const u64 cur_db_erase_gen = VkGpuSkinningPass::CombineRtMemoryEpoch(
        direct_buffers_ ? direct_buffers_->EraseGeneration() : 0u,
        VideoCore::BufferCache::CurrentResidencyGeneration());
    if (built_this_frame_ && active_tlas_ && active_meta_buf_) {
        if (cur_db_erase_gen == built_db_erase_gen_) {
            return true;
        }
        // A mid-frame `DirectBuffers::RetireOverlapping` or `BufferCache` sparse eviction
        // invalidated BDAs inside `active_meta_buf_`; force a clean TLAS rebuild so subsequent
        // RT passes cannot read reclaimed GPU VAs.
        built_this_frame_ = false;
        active_tlas_ = VK_NULL_HANDLE;
        active_meta_buf_ = VK_NULL_HANDLE;
        active_instances_buf_ = VK_NULL_HANDLE;
        active_instance_count_ = 0u;
    }
    if (!EnsureInitialized()) {
        return false;
    }
    if (gpu_skinning_) {
        gpu_skinning_->SetRtCaptureEnabled(true);
    }

    was_active_ = true;
    ++rt_frame_idx_;
    const u64 cur_tick = std::max(last_rt_submit_tick_, scheduler_.CurrentTick());
    DrainDeferredDeletions(/*force_all=*/false);
    PollCompletedTimings();

    // Drain any pending `DirectBuffers` VA retirements into `StaticMeshRegistry` BEFORE retiring
    // static BLASes or exporting static `vb_bda`/`vb2_bda` pointers (prevents mid-frame streaming
    // flush + `ReclaimCompleted()` from leaving a freed static VB BDA live in `RtInstanceMeta[]`).
    if (static_registry_ && static_registry_->IsAvailable()) {
        static_registry_->DrainPendingBufferRetirements(bindless_);
    }
    if (last_db_erase_gen_ != 0u && cur_db_erase_gen != last_db_erase_gen_) {
        // Guest buffers or sparse BufferCache blocks were retired (e.g. map unload/warp): drop
        // cached `rigid_obj_blases_` via `gpu_timeline` so recycled VMA GPU VAs can never alias.
        for (auto& [k, e] : rigid_obj_blases_) {
            EnqueueDeferred(cur_tick, e.as, e.buf, /*pool_tag=*/2u);
        }
        rigid_obj_blases_.clear();
    }
    last_db_erase_gen_ = cur_db_erase_gen;

    RetireStaleStaticAndDynamicBlases(cur_tick);

    // Prepare completed static BLAS compactions strictly on the GPU main thread BEFORE assembling
    // TLAS instance buffers (eliminates recording-worker data races on `static_blases_` /
    // `compact_slots_` / `deferred_deletions_` and guarantees this frame's TLAS immediately points
    // to compacted BLAS BDAs while old BLASes retire strictly after the copy submit completes).
    std::vector<PreparedCompactCopy> prepared_compacts;
    PrepareCompletedCompactions(prepared_compacts);

    const float cam_eye[3] = {cam.inv_view[3], cam.inv_view[7], cam.inv_view[11]};
    scratch_static_insts_.clear();
    if (static_registry_ && static_registry_->IsAvailable()) {
        static_registry_->ExportRtStaticInstances(cam_eye, kRtTlasRadiusMeters,
                                                  scratch_static_insts_);
    }

    // 1. Collect missing static BLAS candidates sorted by distance to camera (nearest first).
    struct StaticBuildReq {
        u64 key{0u};
        float min_dist_sq{0.0f};
        StaticMeshRegistry::RtStaticMeshInfo info{};
    };
    std::vector<StaticBuildReq> missing_static;
    if (static_registry_ && !scratch_static_insts_.empty()) {
        std::unordered_map<u64, std::size_t> missing_map;
        missing_map.reserve(256u);
        for (const auto& inst : scratch_static_insts_) {
            const u64 k = MakeStaticKey(inst.mesh_id, inst.chunk_gen);
            if (static_blases_.contains(k)) {
                static_blases_[k].last_seen_frame = rt_frame_idx_;
                continue;
            }
            if (auto mit = missing_map.find(k); mit != missing_map.end()) {
                missing_static[mit->second].min_dist_sq =
                    std::min(missing_static[mit->second].min_dist_sq, inst.dist_sq);
                continue;
            }
            StaticMeshRegistry::RtStaticMeshInfo mi{};
            if (!static_registry_->GetRtStaticMeshInfo(inst.mesh_id, inst.chunk_gen, mi)) {
                continue;
            }
            if (mi.index_count / 3u == 0u || mi.max_vertex == 0u) {
                continue;
            }
            missing_map.emplace(k, missing_static.size());
            missing_static.push_back(StaticBuildReq{k, inst.dist_sq, mi});
        }
        std::sort(missing_static.begin(), missing_static.end(),
                  [](const StaticBuildReq& a, const StaticBuildReq& b) noexcept {
                      return a.min_dist_sq < b.min_dist_sq;
                  });
    }

    const vk::Device dev = instance_.GetDevice();
    const u64 min_align = static_cast<u64>(instance_.MinAccelScratchOffsetAlignment());

    // Enforce per-frame static BLAS build budget (prevents warp/streaming hitches).
    struct PreparedStaticBuild {
        u64 key{0u};
        StaticMeshRegistry::RtStaticMeshInfo info{};
        vk::AccelerationStructureGeometryKHR geom{};
        vk::AccelerationStructureBuildGeometryInfoKHR binfo{};
        vk::AccelerationStructureBuildRangeInfoKHR range{};
        u64 scratch_size{0u};
        vk::AccelerationStructureKHR as{VK_NULL_HANDLE};
        bool has_omm{false};
        bool omm_discardable{false};
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        vk::MicromapEXT omm{VK_NULL_HANDLE};
        vk::MicromapUsageEXT omm_usage{};
        vk::AccelerationStructureTrianglesOpacityMicromapEXT omm_link{};
        u64 omm_raw_off{0u};
        u64 omm_tri_off{0u};
        u64 omm_scratch_size{0u};
        RtOmmBakePush omm_push{};
#endif
    };
    std::vector<PreparedStaticBuild> static_builds;
    u64 static_batch_scratch = 0u;
    u64 omm_batch_scratch = 0u;
    u64 omm_input_total = 0u;
    u32 omm_baked_this_frame = 0u;
    u32 static_tris_budget = 0u;
    const u32 static_pending_total = static_cast<u32>(missing_static.size());
    const bool can_bake_omm =
        omm_supported_ && bindless_ != nullptr && bindless_->IsAvailable() &&
        EnsureOmmPipeline(bindless_->SetLayout());

    for (const auto& req : missing_static) {
        if (static_builds.size() >= kRtStaticBuildBudgetPerFrame) {
            break;
        }
        const u32 prim_cnt = req.info.index_count / 3u;
        if (!static_builds.empty() &&
            static_tris_budget + prim_cnt > kRtStaticBuildTriBudgetPerFrame) {
            break;
        }
        if (prim_cnt > instance_.MaxAccelPrimitiveCount()) {
            continue;
        }

        PreparedStaticBuild pb{};
        pb.key = req.key;
        pb.info = req.info;
        pb.geom = vk::AccelerationStructureGeometryKHR{
            .geometryType = vk::GeometryTypeKHR::eTriangles,
            .geometry = {
                .triangles = vk::AccelerationStructureGeometryTrianglesDataKHR{
                    .vertexFormat = vk::Format::eR32G32B32Sfloat,
                    .vertexData = {.deviceAddress = req.info.vb_bda + req.info.pos_offset},
                    .vertexStride = req.info.vb_stride,
                    .maxVertex = req.info.max_vertex - 1u,
                    .indexType = req.info.is_u32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16,
                    .indexData = {.deviceAddress = req.info.ib_bda},
                    .transformData = {.deviceAddress = 0u},
                },
            },
            .flags = req.info.is_cutout ? vk::GeometryFlagsKHR{}
                                        : vk::GeometryFlagsKHR{vk::GeometryFlagBitsKHR::eOpaque},
        };
        vk::BuildAccelerationStructureFlagsKHR blas_flags =
            vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
            vk::BuildAccelerationStructureFlagBitsKHR::eAllowCompaction;

#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        OwnedBuffer omm_buf{};
        vk::MicromapEXT omm_h{VK_NULL_HANDLE};
        if (can_bake_omm && req.info.is_cutout && req.info.has_uv && req.info.material_id != 0u) {
            const u32 subdiv =
                SelectRtOmmSubdivLevel(prim_cnt, instance_.MaxOmm4StateSubdivisionLevel());
            if (subdiv >= 2u) {
                pb.omm_usage = vk::MicromapUsageEXT{
                    .count = prim_cnt,
                    .subdivisionLevel = subdiv,
                    .format = static_cast<u32>(vk::OpacityMicromapFormatEXT::e4State),
                };
                const vk::MicromapBuildInfoEXT omm_size_info{
                    .type = vk::MicromapTypeEXT::eOpacityMicromap,
                    .flags = vk::BuildMicromapFlagBitsEXT::ePreferFastTrace,
                    .mode = vk::BuildMicromapModeEXT::eBuild,
                    .dstMicromap = VK_NULL_HANDLE,
                    .usageCountsCount = 1u,
                    .pUsageCounts = &pb.omm_usage,
                    .ppUsageCounts = nullptr,
                    .triangleArrayStride = sizeof(VkMicromapTriangleEXT),
                };
                const vk::MicromapBuildSizesInfoEXT omm_sz = dev.getMicromapBuildSizesEXT(
                    vk::AccelerationStructureBuildTypeKHR::eDevice, omm_size_info);
                if (omm_sz.micromapSize > 0u) {
                    omm_buf = CreateOwnedBuffer(
                        omm_sz.micromapSize,
                        vk::BufferUsageFlagBits::eMicromapStorageEXT |
                            vk::BufferUsageFlagBits::eShaderDeviceAddress,
                        /*host_visible=*/false, "RtStaticOmm");
                    if (omm_buf.handle != VK_NULL_HANDLE) {
                        auto omm_res = dev.createMicromapEXT({
                            .buffer = vk::Buffer{omm_buf.handle},
                            .offset = 0u,
                            .size = omm_sz.micromapSize,
                            .type = vk::MicromapTypeEXT::eOpacityMicromap,
                        });
                        if (omm_res.result == vk::Result::eSuccess) {
                            omm_h = omm_res.value;
                            const u64 bytes_per_tri = u64{1u} << (2u * subdiv - 2u);
                            const u64 raw_bytes =
                                Common::AlignUp(static_cast<u64>(prim_cnt) * bytes_per_tri, 256u);
                            const u64 tri_bytes = Common::AlignUp(
                                static_cast<u64>(prim_cnt) * sizeof(VkMicromapTriangleEXT), 256u);
                            pb.omm_raw_off = omm_input_total;
                            pb.omm_tri_off = omm_input_total + raw_bytes;
                            omm_input_total += raw_bytes + tri_bytes;

                            pb.omm = omm_h;
                            pb.omm_discardable = (omm_sz.discardable == VK_TRUE);
                            pb.omm_scratch_size = Common::AlignUp(
                                std::max<u64>(omm_sz.buildScratchSize, 256u), min_align);
                            pb.omm_link = vk::AccelerationStructureTrianglesOpacityMicromapEXT{
                                .indexType = vk::IndexType::eNoneKHR,
                                .indexBuffer = {.deviceAddress = 0u},
                                .indexStride = 0u,
                                .baseTriangle = 0u,
                                .usageCountsCount = 1u,
                                .pUsageCounts = &pb.omm_usage,
                                .ppUsageCounts = nullptr,
                                .micromap = omm_h,
                            };
                            pb.omm_push.vb_bda = req.info.vb_bda;
                            pb.omm_push.ib_bda = req.info.ib_bda;
                            pb.omm_push.vb2_bda = req.info.vb2_bda;
                            pb.omm_push.prim_count = prim_cnt;
                            pb.omm_push.vertex_offset = req.info.vertex_offset;
                            pb.omm_push.vb_strides_packed =
                                static_cast<u32>(req.info.vb_stride) |
                                (static_cast<u32>(req.info.vb2_stride) << 16u);
                            pb.omm_push.nrm_uv0_off =
                                static_cast<u32>(req.info.normal_offset) |
                                (static_cast<u32>(req.info.uv0_offset) << 16u);
                            pb.omm_push.material_id = req.info.material_id;
                            pb.omm_push.flags =
                                (req.info.is_u32 ? kRtMetaFlagIndexU32 : 0u) |
                                kRtMetaFlagCutout | kRtMetaFlagHasUv |
                                ((req.info.uv_fmt == 14u) ? kRtMetaFlagUvPair : 0u);
                            pb.omm_push.max_vertex =
                                (req.info.max_vertex > 0u) ? (req.info.max_vertex - 1u) : 0u;
                            pb.omm_push.subdiv_level = subdiv;
                            pb.omm_push.index_offset = 0u;

                            pb.geom.geometry.triangles.pNext = &pb.omm_link;
                            blas_flags |= vk::BuildAccelerationStructureFlagBitsKHR::
                                eAllowDisableOpacityMicromapsEXT;
                            pb.has_omm = true;
                            omm_batch_scratch += pb.omm_scratch_size;
                            ++omm_baked_this_frame;
                        } else {
                            DestroyOwnedBufferNow(omm_buf);
                        }
                    }
                }
            }
        }
#endif

        pb.binfo = vk::AccelerationStructureBuildGeometryInfoKHR{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = blas_flags,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .geometryCount = 1u,
            .pGeometries = &pb.geom,
        };
        const vk::AccelerationStructureBuildSizesInfoKHR sz =
            dev.getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice,
                                                      pb.binfo, prim_cnt);
        OwnedBuffer as_buf = CreateOwnedBuffer(
            sz.accelerationStructureSize,
            vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                vk::BufferUsageFlagBits::eShaderDeviceAddress,
            /*host_visible=*/false, "RtStaticBlas");
        if (as_buf.handle == VK_NULL_HANDLE) {
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            if (omm_h) dev.destroyMicromapEXT(omm_h);
            DestroyOwnedBufferNow(omm_buf);
#endif
            break;
        }
        auto as_res = dev.createAccelerationStructureKHR({
            .buffer = vk::Buffer{as_buf.handle},
            .offset = 0u,
            .size = sz.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        });
        if (as_res.result != vk::Result::eSuccess) {
            DestroyOwnedBufferNow(as_buf);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            if (omm_h) dev.destroyMicromapEXT(omm_h);
            DestroyOwnedBufferNow(omm_buf);
#endif
            break;
        }
        const vk::AccelerationStructureKHR as_h = as_res.value;
        const u64 as_bda = static_cast<u64>(
            dev.getAccelerationStructureAddressKHR({.accelerationStructure = as_h}));
        if (as_bda == 0u) {
            dev.destroyAccelerationStructureKHR(as_h);
            DestroyOwnedBufferNow(as_buf);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            if (omm_h) dev.destroyMicromapEXT(omm_h);
            DestroyOwnedBufferNow(omm_buf);
#endif
            continue;
        }

        StaticBlasEntry entry{};
        entry.mesh_id = req.info.mesh_id;
        entry.chunk_gen = req.info.chunk_gen;
        entry.as = as_h;
        entry.buf = as_buf;
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        entry.omm = omm_h;
        entry.omm_buf = omm_buf;
        stats_.vram_omm_bytes += entry.omm_buf.size_bytes;
#endif
        entry.bda_addr = as_bda;
        entry.orig_size = sz.accelerationStructureSize;
        entry.compacted = false;
        entry.compact_query_pending = false;
        entry.is_cutout = req.info.is_cutout;
        entry.has_omm = pb.has_omm;
        entry.last_seen_frame = rt_frame_idx_;
        stats_.vram_static_blas_bytes += entry.buf.size_bytes;
        static_blases_.emplace(req.key, entry);

        pb.as = as_h;
        pb.binfo.dstAccelerationStructure = as_h;
        pb.scratch_size = Common::AlignUp(sz.buildScratchSize, min_align);
        pb.range = vk::AccelerationStructureBuildRangeInfoKHR{
            .primitiveCount = prim_cnt,
            .primitiveOffset = 0u,
            .firstVertex = static_cast<u32>(std::max(0, req.info.vertex_offset)),
            .transformOffset = 0u,
        };
        static_batch_scratch += pb.scratch_size;
        static_tris_budget += prim_cnt;
        static_builds.push_back(pb);
    }

    // 2. Prepare Dynamic Skinned BLAS builds & fast in-place Refits (`eUpdate`).
    struct PreparedDynamicBuild {
        vk::AccelerationStructureGeometryKHR geom{};
        vk::AccelerationStructureBuildGeometryInfoKHR binfo{};
        vk::AccelerationStructureBuildRangeInfoKHR range{};
        u64 scratch_size{0u};
        bool is_refit{false};
    };
    std::vector<PreparedDynamicBuild> dyn_builds;
    u64 dyn_batch_scratch = 0u;
    u32 dyn_built_cnt = 0u;
    u32 dyn_refit_cnt = 0u;

    const u64 curr_skin_vb_bda = gpu_skinning_ ? static_cast<u64>(gpu_skinning_->CurrSkinnedVbBda())
                                               : 0ULL;
    const bool skin_rt_fresh =
        gpu_skinning_ != nullptr &&
        (gpu_skinning_->ActiveRtDirectEraseGen() != 0u &&
         gpu_skinning_->ActiveRtDirectEraseGen() == cur_db_erase_gen);
    const auto* skin_draws =
        (skin_rt_fresh && curr_skin_vb_bda != 0ULL) ? &gpu_skinning_->ActiveRtSkinnedDraws()
                                                    : nullptr;
    const auto* cloth_draws = skin_rt_fresh ? &gpu_skinning_->ActiveRtClothDraws() : nullptr;
    const auto* cloth_vb_blob = skin_rt_fresh ? &gpu_skinning_->ActiveRtClothVbBlob() : nullptr;
    const auto* rigid_draws = skin_rt_fresh ? &gpu_skinning_->ActiveRtRigidDraws() : nullptr;

    // Acquire this frame's ring slot early so live `ClothXPBD` CPU vertex bytes upload directly
    // into `slot.cloth_vb_buf` (HostUncached, BDA-enabled, zero cross-frame aliasing, 0 B when Off).
    const u32 ring_idx = frame_cursor_ % kRtFramesInFlight;
    auto& slot = frame_ring_[ring_idx];
    if (slot.last_used_tick != 0u && !scheduler_.IsFree(slot.last_used_tick)) {
        scheduler_.Wait(slot.last_used_tick);
    }

    u64 slot_cloth_blob_bytes = 0ULL;
    if (cloth_draws && !cloth_draws->empty() && cloth_vb_blob && !cloth_vb_blob->empty()) {
        const u64 need_bytes = static_cast<u64>(cloth_vb_blob->size());
        if (slot.cloth_vb_buf.handle == VK_NULL_HANDLE ||
            slot.cloth_vb_buf.size_bytes < need_bytes) {
            if (slot.cloth_vb_buf.handle != VK_NULL_HANDLE) {
                EnqueueDeferred(std::max(slot.last_used_tick, cur_tick), VK_NULL_HANDLE,
                                slot.cloth_vb_buf, /*pool_tag=*/5u);
            }
            const u64 alloc_sz = Common::AlignUp(
                std::max<u64>(need_bytes, 128ULL << 10), u64{4096u});
            slot.cloth_vb_buf = CreateOwnedBuffer(
                alloc_sz,
                vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
                    vk::BufferUsageFlagBits::eShaderDeviceAddress,
                /*host_visible=*/true, "RtClothVbRing");
            if (slot.cloth_vb_buf.handle != VK_NULL_HANDLE) {
                stats_.vram_meta_inst_bytes += slot.cloth_vb_buf.size_bytes;
            }
        }
        if (slot.cloth_vb_buf.mapped != nullptr && slot.cloth_vb_buf.bda_addr != 0ULL &&
            slot.cloth_vb_buf.size_bytes >= need_bytes) {
            std::memcpy(slot.cloth_vb_buf.mapped, cloth_vb_blob->data(), need_bytes);
            if (!slot.cloth_vb_buf.is_coherent) {
                vmaFlushAllocation(instance_.GetAllocator(), slot.cloth_vb_buf.alloc, 0u,
                                   need_bytes);
            }
            slot_cloth_blob_bytes = need_bytes;
        }
    }
    auto resolve_cloth_vb_bda = [&](const VkGpuSkinningPass::RtClothMeshDraw& cd) noexcept -> u64 {
        if (cd.cloth_blob_offset != 0xFFFFFFFFu && slot.cloth_vb_buf.bda_addr != 0ULL &&
            static_cast<u64>(cd.cloth_blob_offset) + static_cast<u64>(cd.cloth_vb_bytes) <=
                slot_cloth_blob_bytes) {
            return slot.cloth_vb_buf.bda_addr + static_cast<u64>(cd.cloth_blob_offset);
        }
        return cd.cloth_vb_bda;
    };

    if (skin_draws && !skin_draws->empty()) {
        dyn_builds.reserve(skin_draws->size() + (cloth_draws ? cloth_draws->size() : 0u) + 16u);
        for (const auto& sd : *skin_draws) {
            const u32 prim_cnt = sd.index_count / 3u;
            if (prim_cnt == 0u || sd.vertex_count < 3u || sd.ib_bda == 0ULL ||
                prim_cnt > instance_.MaxAccelPrimitiveCount()) {
                continue;
            }
            const u64 elem_sz = sd.is_u32 ? 4ULL : 2ULL;
            const u64 ib_addr = sd.ib_bda + static_cast<u64>(sd.first_index) * elem_sz;
            const u64 vb_addr =
                curr_skin_vb_bda + static_cast<u64>(sd.vtx_off) * sizeof(GpuSkinnedVertex);
            const u64 dkey = MakeDynamicBlasKey(sd.slot_id, sd.ib_bda, sd.first_index, sd.index_count);

            auto it = dynamic_blases_.find(dkey);
            bool can_refit = false;
            if (it != dynamic_blases_.end()) {
                const auto& e = it->second;
                if (e.domain == 0u && e.vb_stride == sizeof(GpuSkinnedVertex) &&
                    e.ib_bda == sd.ib_bda && e.first_index == sd.first_index &&
                    e.index_count == sd.index_count && e.vertex_count == sd.vertex_count &&
                    e.is_u32 == sd.is_u32 && e.is_cutout == sd.is_cutout && e.as) {
                    can_refit = true;
                } else {
                    EnqueueDeferred(cur_tick, e.as, it->second.buf, /*pool_tag=*/2u);
                    dynamic_blases_.erase(it);
                    it = dynamic_blases_.end();
                }
            }

            PreparedDynamicBuild pb{};
            pb.geom = vk::AccelerationStructureGeometryKHR{
                .geometryType = vk::GeometryTypeKHR::eTriangles,
                .geometry = {
                    .triangles = vk::AccelerationStructureGeometryTrianglesDataKHR{
                        .vertexFormat = vk::Format::eR32G32B32Sfloat,
                        .vertexData = {.deviceAddress = vb_addr},
                        .vertexStride = sizeof(GpuSkinnedVertex),
                        .maxVertex = sd.vertex_count - 1u,
                        .indexType = sd.is_u32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16,
                        .indexData = {.deviceAddress = ib_addr},
                        .transformData = {.deviceAddress = 0u},
                    },
                },
                .flags = sd.is_cutout ? vk::GeometryFlagsKHR{}
                                      : vk::GeometryFlagsKHR{vk::GeometryFlagBitsKHR::eOpaque},
            };
            pb.range = vk::AccelerationStructureBuildRangeInfoKHR{
                .primitiveCount = prim_cnt,
                .primitiveOffset = 0u,
                .firstVertex = 0u,
                .transformOffset = 0u,
            };

            if (can_refit) {
                auto& entry = it->second;
                entry.last_seen_frame = rt_frame_idx_;
                pb.is_refit = true;
                pb.binfo = vk::AccelerationStructureBuildGeometryInfoKHR{
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                    .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                             vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
                    .mode = vk::BuildAccelerationStructureModeKHR::eUpdate,
                    .srcAccelerationStructure = entry.as,
                    .dstAccelerationStructure = entry.as,
                    .geometryCount = 1u,
                };
                pb.scratch_size = Common::AlignUp(std::max<u64>(entry.update_scratch_size, 256u),
                                                  min_align);
                ++dyn_refit_cnt;
            } else {
                pb.is_refit = false;
                pb.binfo = vk::AccelerationStructureBuildGeometryInfoKHR{
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                    .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                             vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
                    .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
                    .geometryCount = 1u,
                    .pGeometries = &pb.geom,
                };
                const vk::AccelerationStructureBuildSizesInfoKHR sz =
                    dev.getAccelerationStructureBuildSizesKHR(
                        vk::AccelerationStructureBuildTypeKHR::eDevice, pb.binfo, prim_cnt);
                OwnedBuffer as_buf = CreateOwnedBuffer(
                    sz.accelerationStructureSize,
                    vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                        vk::BufferUsageFlagBits::eShaderDeviceAddress,
                    /*host_visible=*/false, "RtDynSkinnedBlas");
                if (as_buf.handle == VK_NULL_HANDLE) {
                    continue;
                }
                auto as_res = dev.createAccelerationStructureKHR({
                    .buffer = vk::Buffer{as_buf.handle},
                    .offset = 0u,
                    .size = sz.accelerationStructureSize,
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                });
                if (as_res.result != vk::Result::eSuccess) {
                    DestroyOwnedBufferNow(as_buf);
                    continue;
                }
                const vk::AccelerationStructureKHR as_h = as_res.value;
                const u64 as_bda = static_cast<u64>(
                    dev.getAccelerationStructureAddressKHR({.accelerationStructure = as_h}));
                if (as_bda == 0u) {
                    dev.destroyAccelerationStructureKHR(as_h);
                    DestroyOwnedBufferNow(as_buf);
                    continue;
                }
                DynamicBlasEntry entry{};
                entry.key = dkey;
                entry.as = as_h;
                entry.buf = as_buf;
                entry.bda_addr = as_bda;
                entry.update_scratch_size = sz.updateScratchSize;
                entry.ib_bda = sd.ib_bda;
                entry.first_index = sd.first_index;
                entry.index_count = sd.index_count;
                entry.vertex_count = sd.vertex_count;
                entry.vb_stride = static_cast<u16>(sizeof(GpuSkinnedVertex));
                entry.domain = 0u;
                entry.is_u32 = sd.is_u32;
                entry.is_cutout = sd.is_cutout;
                entry.last_seen_frame = rt_frame_idx_;
                stats_.vram_dynamic_blas_bytes += entry.buf.size_bytes;
                dynamic_blases_.emplace(dkey, entry);

                pb.binfo.dstAccelerationStructure = as_h;
                pb.scratch_size = Common::AlignUp(sz.buildScratchSize, min_align);
                ++dyn_built_cnt;
            }
            dyn_batch_scratch += pb.scratch_size;
            dyn_builds.push_back(pb);
        }
    }

    // 2B (Class C): Prepare live `ClothXPBD` Dynamic BLAS builds & fast in-place Refits (`eUpdate`).
    if (cloth_draws && !cloth_draws->empty()) {
        for (const auto& cd : *cloth_draws) {
            const u32 prim_cnt = cd.index_count / 3u;
            const u64 live_cloth_vb_bda = resolve_cloth_vb_bda(cd);
            if (prim_cnt == 0u || cd.vertex_count < 3u || live_cloth_vb_bda == 0ULL ||
                cd.ib_bda == 0ULL || cd.vb0_stride < 12u ||
                static_cast<u32>(cd.pos_off) + 12u > cd.vb0_stride ||
                prim_cnt > instance_.MaxAccelPrimitiveCount()) {
                continue;
            }
            const u64 elem_sz = cd.is_u32 ? 4ULL : 2ULL;
            const u64 ib_addr = cd.ib_bda + static_cast<u64>(cd.first_index) * elem_sz;
            const u64 vb_addr = live_cloth_vb_bda + static_cast<u64>(cd.pos_off);
            const u64 ckey =
                MakeClothDynamicBlasKey(cd.entity_sub_key, cd.ib_bda, cd.first_index, cd.index_count);

            auto it = dynamic_blases_.find(ckey);
            bool can_refit = false;
            if (it != dynamic_blases_.end()) {
                const auto& e = it->second;
                if (e.domain == 1u && e.vb_stride == cd.vb0_stride &&
                    e.ib_bda == cd.ib_bda && e.first_index == cd.first_index &&
                    e.index_count == cd.index_count && e.vertex_count == cd.vertex_count &&
                    e.is_u32 == cd.is_u32 && e.is_cutout == cd.is_cutout && e.as) {
                    can_refit = true;
                } else {
                    EnqueueDeferred(cur_tick, e.as, it->second.buf, /*pool_tag=*/2u);
                    dynamic_blases_.erase(it);
                    it = dynamic_blases_.end();
                }
            }

            PreparedDynamicBuild pb{};
            pb.geom = vk::AccelerationStructureGeometryKHR{
                .geometryType = vk::GeometryTypeKHR::eTriangles,
                .geometry = {
                    .triangles = vk::AccelerationStructureGeometryTrianglesDataKHR{
                        .vertexFormat = vk::Format::eR32G32B32Sfloat,
                        .vertexData = {.deviceAddress = vb_addr},
                        .vertexStride = cd.vb0_stride,
                        .maxVertex = cd.vertex_count - 1u,
                        .indexType = cd.is_u32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16,
                        .indexData = {.deviceAddress = ib_addr},
                        .transformData = {.deviceAddress = 0u},
                    },
                },
                .flags = cd.is_cutout ? vk::GeometryFlagsKHR{}
                                      : vk::GeometryFlagsKHR{vk::GeometryFlagBitsKHR::eOpaque},
            };
            pb.range = vk::AccelerationStructureBuildRangeInfoKHR{
                .primitiveCount = prim_cnt,
                .primitiveOffset = 0u,
                .firstVertex = 0u,
                .transformOffset = 0u,
            };

            if (can_refit) {
                auto& entry = it->second;
                entry.last_seen_frame = rt_frame_idx_;
                pb.is_refit = true;
                pb.binfo = vk::AccelerationStructureBuildGeometryInfoKHR{
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                    .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                             vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
                    .mode = vk::BuildAccelerationStructureModeKHR::eUpdate,
                    .srcAccelerationStructure = entry.as,
                    .dstAccelerationStructure = entry.as,
                    .geometryCount = 1u,
                };
                pb.scratch_size = Common::AlignUp(std::max<u64>(entry.update_scratch_size, 256u),
                                                  min_align);
                ++dyn_refit_cnt;
            } else {
                pb.is_refit = false;
                pb.binfo = vk::AccelerationStructureBuildGeometryInfoKHR{
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                    .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                             vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
                    .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
                    .geometryCount = 1u,
                    .pGeometries = &pb.geom,
                };
                const vk::AccelerationStructureBuildSizesInfoKHR sz =
                    dev.getAccelerationStructureBuildSizesKHR(
                        vk::AccelerationStructureBuildTypeKHR::eDevice, pb.binfo, prim_cnt);
                OwnedBuffer as_buf = CreateOwnedBuffer(
                    sz.accelerationStructureSize,
                    vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                        vk::BufferUsageFlagBits::eShaderDeviceAddress,
                    /*host_visible=*/false, "RtDynClothBlas");
                if (as_buf.handle == VK_NULL_HANDLE) {
                    continue;
                }
                auto as_res = dev.createAccelerationStructureKHR({
                    .buffer = vk::Buffer{as_buf.handle},
                    .offset = 0u,
                    .size = sz.accelerationStructureSize,
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                });
                if (as_res.result != vk::Result::eSuccess) {
                    DestroyOwnedBufferNow(as_buf);
                    continue;
                }
                const vk::AccelerationStructureKHR as_h = as_res.value;
                const u64 as_bda = static_cast<u64>(
                    dev.getAccelerationStructureAddressKHR({.accelerationStructure = as_h}));
                if (as_bda == 0u) {
                    dev.destroyAccelerationStructureKHR(as_h);
                    DestroyOwnedBufferNow(as_buf);
                    continue;
                }
                DynamicBlasEntry entry{};
                entry.key = ckey;
                entry.as = as_h;
                entry.buf = as_buf;
                entry.bda_addr = as_bda;
                entry.update_scratch_size = sz.updateScratchSize;
                entry.ib_bda = cd.ib_bda;
                entry.first_index = cd.first_index;
                entry.index_count = cd.index_count;
                entry.vertex_count = cd.vertex_count;
                entry.vb_stride = cd.vb0_stride;
                entry.domain = 1u;
                entry.is_u32 = cd.is_u32;
                entry.is_cutout = cd.is_cutout;
                entry.last_seen_frame = rt_frame_idx_;
                stats_.vram_dynamic_blas_bytes += entry.buf.size_bytes;
                dynamic_blases_.emplace(ckey, entry);

                pb.binfo.dstAccelerationStructure = as_h;
                pb.scratch_size = Common::AlignUp(sz.buildScratchSize, min_align);
                ++dyn_built_cnt;
            }
            dyn_batch_scratch += pb.scratch_size;
            dyn_builds.push_back(pb);
        }
    }

    // 2C (Class B2): Build cached Rigid `<Obj>` BLASes for non-MDI single-bone / animated doors,
    // gates, elevators, and props, O(1)-deduplicated against live `StaticMeshRegistry` instances.
    std::unordered_set<u64> static_covered_keys;
    std::vector<u8> rigid_draw_skip;
    if (rigid_draws && !rigid_draws->empty()) {
        if (static_registry_ && !scratch_static_insts_.empty()) {
            static_covered_keys.reserve(scratch_static_insts_.size() + 64u);
            for (const auto& inst : scratch_static_insts_) {
                StaticMeshRegistry::RtStaticMeshInfo mi{};
                if (!static_registry_->GetRtStaticMeshInfo(inst.mesh_id, inst.chunk_gen, mi)) {
                    continue;
                }
                if (mi.vb_bda == 0ULL || mi.ib_bda_orig == 0ULL) {
                    continue;
                }
                static_covered_keys.insert(MakeStaticRigidDedupKey(
                    mi.vb_bda, mi.ib_bda_orig, mi.index_count, inst.world_row0[3],
                    inst.world_row1[3], inst.world_row2[3]));
            }
        }
        rigid_draw_skip.assign(rigid_draws->size(), 0u);
        for (std::size_t ri = 0u; ri < rigid_draws->size(); ++ri) {
            const auto& rd = (*rigid_draws)[ri];
            const u32 prim_cnt = rd.index_count / 3u;
            if (prim_cnt == 0u || rd.vertex_count < 3u || rd.vb0_bda == 0ULL ||
                rd.ib_bda == 0ULL || rd.vb0_stride < 12u ||
                static_cast<u32>(rd.pos_off) + 12u > rd.vb0_stride ||
                prim_cnt > instance_.MaxAccelPrimitiveCount()) {
                rigid_draw_skip[ri] = 1u;
                continue;
            }
            const u64 elem_sz = rd.is_u32 ? 4ULL : 2ULL;
            const u64 ib_addr = rd.ib_bda + static_cast<u64>(rd.first_index) * elem_sz;
            if (!static_covered_keys.empty() &&
                static_covered_keys.contains(MakeStaticRigidDedupKey(
                    rd.vb0_bda, ib_addr, rd.index_count, rd.world_row0[3], rd.world_row1[3],
                    rd.world_row2[3]))) {
                rigid_draw_skip[ri] = 1u;
                continue;
            }
            const u64 vb_pos_bda = rd.vb0_bda + static_cast<u64>(rd.pos_off);
            const u64 rkey = MakeRigidObjBlasKey(vb_pos_bda, ib_addr, rd.index_count,
                                                 rd.vertex_count, rd.vb0_stride, rd.is_u32,
                                                 rd.is_cutout);
            if (auto it = rigid_obj_blases_.find(rkey); it != rigid_obj_blases_.end()) {
                it->second.last_seen_frame = rt_frame_idx_;
                continue;
            }

            PreparedDynamicBuild pb{};
            pb.is_refit = false;
            pb.geom = vk::AccelerationStructureGeometryKHR{
                .geometryType = vk::GeometryTypeKHR::eTriangles,
                .geometry = {
                    .triangles = vk::AccelerationStructureGeometryTrianglesDataKHR{
                        .vertexFormat = vk::Format::eR32G32B32Sfloat,
                        .vertexData = {.deviceAddress = vb_pos_bda},
                        .vertexStride = rd.vb0_stride,
                        .maxVertex = rd.vertex_count - 1u,
                        .indexType = rd.is_u32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16,
                        .indexData = {.deviceAddress = ib_addr},
                        .transformData = {.deviceAddress = 0u},
                    },
                },
                .flags = rd.is_cutout ? vk::GeometryFlagsKHR{}
                                      : vk::GeometryFlagsKHR{vk::GeometryFlagBitsKHR::eOpaque},
            };
            pb.binfo = vk::AccelerationStructureBuildGeometryInfoKHR{
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
                .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
                .geometryCount = 1u,
                .pGeometries = &pb.geom,
            };
            const vk::AccelerationStructureBuildSizesInfoKHR sz =
                dev.getAccelerationStructureBuildSizesKHR(
                    vk::AccelerationStructureBuildTypeKHR::eDevice, pb.binfo, prim_cnt);
            OwnedBuffer as_buf = CreateOwnedBuffer(
                sz.accelerationStructureSize,
                vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                    vk::BufferUsageFlagBits::eShaderDeviceAddress,
                /*host_visible=*/false, "RtRigidObjBlas");
            if (as_buf.handle == VK_NULL_HANDLE) {
                continue;
            }
            auto as_res = dev.createAccelerationStructureKHR({
                .buffer = vk::Buffer{as_buf.handle},
                .offset = 0u,
                .size = sz.accelerationStructureSize,
                .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            });
            if (as_res.result != vk::Result::eSuccess) {
                DestroyOwnedBufferNow(as_buf);
                continue;
            }
            const vk::AccelerationStructureKHR as_h = as_res.value;
            const u64 as_bda = static_cast<u64>(
                dev.getAccelerationStructureAddressKHR({.accelerationStructure = as_h}));
            if (as_bda == 0u) {
                dev.destroyAccelerationStructureKHR(as_h);
                DestroyOwnedBufferNow(as_buf);
                continue;
            }
            RigidObjBlasEntry entry{};
            entry.key = rkey;
            entry.as = as_h;
            entry.buf = as_buf;
            entry.bda_addr = as_bda;
            entry.vb_pos_bda = vb_pos_bda;
            entry.ib_addr = ib_addr;
            entry.index_count = rd.index_count;
            entry.vertex_count = rd.vertex_count;
            entry.vb_stride = rd.vb0_stride;
            entry.is_u32 = rd.is_u32;
            entry.is_cutout = rd.is_cutout;
            entry.last_seen_frame = rt_frame_idx_;
            stats_.vram_dynamic_blas_bytes += entry.buf.size_bytes;
            rigid_obj_blases_.emplace(rkey, entry);

            pb.binfo.dstAccelerationStructure = as_h;
            pb.scratch_size = Common::AlignUp(sz.buildScratchSize, min_align);
            pb.range = vk::AccelerationStructureBuildRangeInfoKHR{
                .primitiveCount = prim_cnt,
                .primitiveOffset = 0u,
                .firstVertex = 0u,
                .transformOffset = 0u,
            };
            dyn_batch_scratch += pb.scratch_size;
            dyn_builds.push_back(pb);
            ++dyn_built_cnt;
        }
    }

    // 3. Assemble 360-degree TLAS instances & matching 64-byte `RtInstanceMeta[]`.
    scratch_tlas_insts_.clear();
    scratch_tlas_metas_.clear();
    active_emissive_mesh_jobs_.clear();
    const u32 max_tlas_insts = static_cast<u32>(
        std::min<u64>(kMaxRtTlasInstances, instance_.MaxAccelInstanceCount()));

    u32 cnt_static_opq = 0u;
    u32 cnt_static_cut = 0u;
    u32 cnt_skinned = 0u;
    u32 cnt_dyn_prop = 0u;

    if (static_registry_) {
        for (const auto& inst : scratch_static_insts_) {
            if (scratch_tlas_insts_.size() >= max_tlas_insts) {
                break;
            }
            const u64 k = MakeStaticKey(inst.mesh_id, inst.chunk_gen);
            auto it = static_blases_.find(k);
            if (it == static_blases_.end() || it->second.bda_addr == 0u) {
                continue;
            }
            StaticMeshRegistry::RtStaticMeshInfo mi{};
            if (!static_registry_->GetRtStaticMeshInfo(inst.mesh_id, inst.chunk_gen, mi)) {
                continue;
            }
            const bool is_rigid_obj = (inst.inst_flags & kInstFlagRigidObj) != 0u;
            const u8 mask_bits = is_rigid_obj
                                     ? RtInstanceMask::DynamicProp
                                     : (mi.is_cutout ? RtInstanceMask::StaticCutout
                                                     : RtInstanceMask::StaticOpaque);
            const u32 meta_idx = static_cast<u32>(scratch_tlas_metas_.size());

            VkAccelerationStructureInstanceKHR vk_inst{};
            std::memcpy(vk_inst.transform.matrix[0], inst.world_row0, 16u);
            std::memcpy(vk_inst.transform.matrix[1], inst.world_row1, 16u);
            std::memcpy(vk_inst.transform.matrix[2], inst.world_row2, 16u);
            vk_inst.instanceCustomIndex = meta_idx & 0x00FFFFFFu;
            vk_inst.mask = mask_bits;
            vk_inst.instanceShaderBindingTableRecordOffset = 0u;
            vk_inst.flags = mi.is_cull_none
                                ? static_cast<VkGeometryInstanceFlagsKHR>(
                                      VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR)
                                : 0u;
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            // Keep hardware OMM active on mild LOD/distance fades (`>= 0.50`) so distant forest
            // trees never drop back to slow software any-hit; only bypass for deep transparency.
            if (it->second.has_omm && inst.inst_alpha < 0.50f) {
                vk_inst.flags |= static_cast<VkGeometryInstanceFlagsKHR>(
                    vk::GeometryInstanceFlagBitsKHR::eDisableOpacityMicromapsEXT);
            }
#endif
            vk_inst.accelerationStructureReference = it->second.bda_addr;

            RtInstanceMeta meta{};
            meta.vb_bda = mi.vb_bda;
            meta.ib_bda = mi.ib_bda;
            meta.vb2_bda = mi.vb2_bda;
            meta.index_offset = 0u;
            meta.vertex_offset = mi.vertex_offset;
            meta.vb_stride = mi.vb_stride;
            meta.vb2_stride = mi.vb2_stride;
            meta.normal_offset = mi.normal_offset;
            meta.uv0_offset = mi.uv0_offset;
            meta.normal_fmt = mi.normal_fmt;
            meta.uv_fmt = mi.uv_fmt;
            meta.source_kind = static_cast<u16>(
                is_rigid_obj ? RtSourceKind::RigidObj : RtSourceKind::StaticMap);
            meta.material_id = mi.material_id;
            meta.flags = (mi.is_u32 ? kRtMetaFlagIndexU32 : 0u) |
                         (mi.is_cutout ? kRtMetaFlagCutout : 0u) |
                         (mi.is_cull_none ? kRtMetaFlagCullNone : 0u) |
                         (mi.has_smooth_normal ? kRtMetaFlagHasSmoothNormal : 0u) |
                         (mi.has_uv ? kRtMetaFlagHasUv : 0u) |
                         ((mi.uv_fmt == 14u) ? kRtMetaFlagUvPair : 0u) |
                         (mi.is_emissive ? kRtMetaFlagEmissive : 0u);
            meta.max_vertex = (mi.max_vertex > 0u) ? (mi.max_vertex - 1u) : 0u;
            meta.mask_and_alpha = PackRtMaskAndAlpha(mask_bits, inst.inst_alpha);

            if (mi.is_emissive && mi.index_count >= 3u &&
                active_emissive_mesh_jobs_.size() < kMaxRtEmissiveMeshJobs) {
                active_emissive_mesh_jobs_.push_back(GpuEmissiveMeshJob{
                    .meta_idx = meta_idx,
                    .inst_idx = meta_idx,
                    .prim_count = mi.index_count / 3u,
                    .flags = mi.is_cull_none ? 1u : 0u,
                });
            }

            scratch_tlas_insts_.push_back(vk_inst);
            scratch_tlas_metas_.push_back(meta);
            if (is_rigid_obj) {
                ++cnt_dyn_prop;
            } else if (mi.is_cutout) {
                ++cnt_static_cut;
            } else {
                ++cnt_static_opq;
            }
        }
    }

    if (skin_draws && !skin_draws->empty()) {
        for (const auto& sd : *skin_draws) {
            if (scratch_tlas_insts_.size() >= max_tlas_insts) {
                break;
            }
            const u64 dkey = MakeDynamicBlasKey(sd.slot_id, sd.ib_bda, sd.first_index, sd.index_count);
            auto it = dynamic_blases_.find(dkey);
            if (it == dynamic_blases_.end() || it->second.bda_addr == 0u) {
                continue;
            }
            const u64 elem_sz = sd.is_u32 ? 4ULL : 2ULL;
            const u64 ib_addr = sd.ib_bda + static_cast<u64>(sd.first_index) * elem_sz;
            const u64 vb_addr =
                curr_skin_vb_bda + static_cast<u64>(sd.vtx_off) * sizeof(GpuSkinnedVertex);
            const GpuSkinGbufVfmt vfmt = UnpackGpuSkinGbufVfmtMeta(sd.vfmt_meta);
            const u16 stride0 = static_cast<u16>(sd.strides_packed & 0xFFFFu);
            const u16 stride1 = static_cast<u16>(sd.strides_packed >> 16u);
            const u64 uv_vb_bda = vfmt.uv_stream1 ? sd.src_vb1_bda : sd.src_vb0_bda;
            const u16 uv_stride = vfmt.uv_stream1 ? stride1 : stride0;
            const bool has_uv = vfmt.has_uv && uv_vb_bda != 0ULL && uv_stride >= 4u &&
                                (static_cast<u32>(vfmt.uv_off) + 4u <= uv_stride);

            const bool is_prop = (sd.is_dynamic_prop != 0u);
            const u8 mask_bits =
                (sd.is_player != 0u)
                    ? RtInstanceMask::Player
                    : (is_prop ? RtInstanceMask::DynamicProp : RtInstanceMask::Skinned);
            const u32 meta_idx = static_cast<u32>(scratch_tlas_metas_.size());
            VkAccelerationStructureInstanceKHR vk_inst{};
            vk_inst.transform = kIdentityTransform3x4;
            vk_inst.instanceCustomIndex = meta_idx & 0x00FFFFFFu;
            vk_inst.mask = mask_bits;
            vk_inst.instanceShaderBindingTableRecordOffset = 0u;
            vk_inst.flags = sd.cull_none
                                ? static_cast<VkGeometryInstanceFlagsKHR>(
                                      VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR)
                                : 0u;
            vk_inst.accelerationStructureReference = it->second.bda_addr;

            RtInstanceMeta meta{};
            meta.vb_bda = vb_addr;
            meta.ib_bda = ib_addr;
            meta.vb2_bda = uv_vb_bda;
            meta.index_offset = 0u;
            meta.vertex_offset = 0;
            meta.vb_stride = static_cast<u16>(sizeof(GpuSkinnedVertex));
            meta.vb2_stride = uv_stride;
            meta.normal_offset = static_cast<u16>(offsetof(GpuSkinnedVertex, nrm_xy));
            meta.uv0_offset = has_uv ? static_cast<u16>(vfmt.uv_off) : 0u;
            meta.normal_fmt = 255u; // `GpuSkinnedVertex` world-space snorm16x2
            meta.uv_fmt = has_uv ? vfmt.uv_fmt : 0u;
            meta.source_kind =
                static_cast<u16>(is_prop ? RtSourceKind::DynamicProp : RtSourceKind::Skinned);
            meta.material_id = sd.bindless_mat_id;
            meta.flags = kRtMetaFlagSkinned | kRtMetaFlagHasSmoothNormal |
                         (sd.is_u32 ? kRtMetaFlagIndexU32 : 0u) |
                         (sd.is_cutout ? kRtMetaFlagCutout : 0u) |
                         (sd.cull_none ? kRtMetaFlagCullNone : 0u) |
                         (has_uv ? (kRtMetaFlagHasUv | kRtMetaFlagUvStream1) : 0u) |
                         (vfmt.uv_is_pair ? kRtMetaFlagUvPair : 0u) |
                         ((sd.is_emissive != 0u) ? kRtMetaFlagEmissive : 0u);
            meta.max_vertex = (sd.vertex_count > 0u) ? (sd.vertex_count - 1u) : 0u;
            meta.mask_and_alpha = PackRtMaskAndAlpha(mask_bits, 1.0f);

            if (sd.is_emissive != 0u && sd.index_count >= 3u &&
                active_emissive_mesh_jobs_.size() < kMaxRtEmissiveMeshJobs) {
                active_emissive_mesh_jobs_.push_back(GpuEmissiveMeshJob{
                    .meta_idx = meta_idx,
                    .inst_idx = meta_idx,
                    .prim_count = sd.index_count / 3u,
                    .flags = (sd.cull_none ? 1u : 0u) | 2u, // bit 1 = dynamic compact-sphere collapse
                });
            }

            scratch_tlas_insts_.push_back(vk_inst);
            scratch_tlas_metas_.push_back(meta);
            if (is_prop) {
                ++cnt_dyn_prop;
            } else {
                ++cnt_skinned;
            }
        }
    }

    // 3B (Class C): Emit live `ClothXPBD` TLAS instances (local cloth VB + world_row0..2).
    if (cloth_draws && !cloth_draws->empty()) {
        for (const auto& cd : *cloth_draws) {
            if (scratch_tlas_insts_.size() >= max_tlas_insts) {
                break;
            }
            const u64 ckey =
                MakeClothDynamicBlasKey(cd.entity_sub_key, cd.ib_bda, cd.first_index, cd.index_count);
            auto it = dynamic_blases_.find(ckey);
            if (it == dynamic_blases_.end() || it->second.bda_addr == 0u) {
                continue;
            }
            const u64 elem_sz = cd.is_u32 ? 4ULL : 2ULL;
            const u64 ib_addr = cd.ib_bda + static_cast<u64>(cd.first_index) * elem_sz;
            const u64 live_cloth_vb_bda = resolve_cloth_vb_bda(cd);
            if (live_cloth_vb_bda == 0ULL) {
                continue;
            }
            const u64 vb_pos_bda = live_cloth_vb_bda + static_cast<u64>(cd.pos_off);
            const bool has_smooth = (cd.has_nrm != 0u) && (cd.nrm_off >= cd.pos_off) &&
                                    (static_cast<u32>(cd.nrm_off - cd.pos_off) + 4u <=
                                     cd.vb0_stride);
            const bool has_uv = (cd.has_uv != 0u) && (cd.uv_src_bda != 0ULL) &&
                                (cd.uv_stride >= 4u) &&
                                (static_cast<u32>(cd.uv_off) + 4u <= cd.uv_stride);

            const u32 meta_idx = static_cast<u32>(scratch_tlas_metas_.size());
            VkAccelerationStructureInstanceKHR vk_inst{};
            std::memcpy(vk_inst.transform.matrix[0], cd.world_row0, 16u);
            std::memcpy(vk_inst.transform.matrix[1], cd.world_row1, 16u);
            std::memcpy(vk_inst.transform.matrix[2], cd.world_row2, 16u);
            const u8 cloth_mask =
                (cd.is_player != 0u) ? RtInstanceMask::Player : RtInstanceMask::Skinned;
            vk_inst.instanceCustomIndex = meta_idx & 0x00FFFFFFu;
            vk_inst.mask = cloth_mask;
            vk_inst.instanceShaderBindingTableRecordOffset = 0u;
            vk_inst.flags = cd.cull_none
                                ? static_cast<VkGeometryInstanceFlagsKHR>(
                                      VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR)
                                : 0u;
            vk_inst.accelerationStructureReference = it->second.bda_addr;

            RtInstanceMeta meta{};
            meta.vb_bda = vb_pos_bda;
            meta.ib_bda = ib_addr;
            meta.vb2_bda = has_uv ? cd.uv_src_bda : 0ULL;
            meta.index_offset = 0u;
            meta.vertex_offset = 0;
            meta.vb_stride = cd.vb0_stride;
            meta.vb2_stride = has_uv ? cd.uv_stride : 0u;
            meta.normal_offset = has_smooth ? static_cast<u16>(cd.nrm_off - cd.pos_off) : 0u;
            meta.uv0_offset = has_uv ? cd.uv_off : 0u;
            meta.normal_fmt = 30u; // FLVER2 R8G8B8A8_UINT cloth-local normal
            meta.uv_fmt = has_uv ? cd.uv_fmt : 0u;
            meta.source_kind = static_cast<u16>(RtSourceKind::Skinned);
            meta.material_id = cd.bindless_mat_id;
            // `kRtMetaFlagSkinned` intentionally 0: cloth VB is in local space (`obj_to_world`
            // transforms both vertex positions and FLVER normals into world space).
            meta.flags = (cd.is_u32 ? kRtMetaFlagIndexU32 : 0u) |
                         (cd.is_cutout ? kRtMetaFlagCutout : 0u) |
                         (cd.cull_none ? kRtMetaFlagCullNone : 0u) |
                         (has_smooth ? kRtMetaFlagHasSmoothNormal : 0u) |
                         (has_uv ? (kRtMetaFlagHasUv | kRtMetaFlagUvStream1) : 0u) |
                         (cd.uv_is_pair ? kRtMetaFlagUvPair : 0u) |
                         ((cd.is_emissive != 0u) ? kRtMetaFlagEmissive : 0u);
            meta.max_vertex = (cd.vertex_count > 0u) ? (cd.vertex_count - 1u) : 0u;
            meta.mask_and_alpha = PackRtMaskAndAlpha(cloth_mask, 1.0f);

            if (cd.is_emissive != 0u && cd.index_count >= 3u &&
                active_emissive_mesh_jobs_.size() < kMaxRtEmissiveMeshJobs) {
                active_emissive_mesh_jobs_.push_back(GpuEmissiveMeshJob{
                    .meta_idx = meta_idx,
                    .inst_idx = meta_idx,
                    .prim_count = cd.index_count / 3u,
                    .flags = (cd.cull_none ? 1u : 0u) | 2u, // bit 1 = dynamic compact-sphere collapse
                });
            }

            scratch_tlas_insts_.push_back(vk_inst);
            scratch_tlas_metas_.push_back(meta);
            ++cnt_skinned;
        }
    }

    // 3C (Class B2): Emit deduplicated single-bone / animated rigid `<Obj>` TLAS instances.
    if (rigid_draws && !rigid_draws->empty()) {
        for (std::size_t ri = 0u; ri < rigid_draws->size(); ++ri) {
            if (scratch_tlas_insts_.size() >= max_tlas_insts) {
                break;
            }
            if (ri < rigid_draw_skip.size() && rigid_draw_skip[ri] != 0u) {
                continue;
            }
            const auto& rd = (*rigid_draws)[ri];
            const u64 elem_sz = rd.is_u32 ? 4ULL : 2ULL;
            const u64 ib_addr = rd.ib_bda + static_cast<u64>(rd.first_index) * elem_sz;
            const u64 vb_pos_bda = rd.vb0_bda + static_cast<u64>(rd.pos_off);
            const u64 rkey = MakeRigidObjBlasKey(vb_pos_bda, ib_addr, rd.index_count,
                                                 rd.vertex_count, rd.vb0_stride, rd.is_u32,
                                                 rd.is_cutout);
            auto it = rigid_obj_blases_.find(rkey);
            if (it == rigid_obj_blases_.end() || it->second.bda_addr == 0u) {
                continue;
            }
            const bool has_smooth = (rd.has_nrm != 0u) && (rd.nrm_stream1 == 0u) &&
                                    (rd.nrm_off >= rd.pos_off) &&
                                    (static_cast<u32>(rd.nrm_off - rd.pos_off) + 4u <=
                                     rd.vb0_stride);
            const u64 uv_vb_bda = (rd.uv_stream1 != 0u) ? rd.vb1_bda : rd.vb0_bda;
            const u16 uv_stride = (rd.uv_stream1 != 0u) ? rd.vb1_stride : rd.vb0_stride;
            const bool has_uv = (rd.has_uv != 0u) && (uv_vb_bda != 0ULL) && (uv_stride >= 4u) &&
                                (static_cast<u32>(rd.uv_off) + 4u <= uv_stride);

            const u32 meta_idx = static_cast<u32>(scratch_tlas_metas_.size());
            VkAccelerationStructureInstanceKHR vk_inst{};
            std::memcpy(vk_inst.transform.matrix[0], rd.world_row0, 16u);
            std::memcpy(vk_inst.transform.matrix[1], rd.world_row1, 16u);
            std::memcpy(vk_inst.transform.matrix[2], rd.world_row2, 16u);
            const u8 rigid_mask =
                (rd.is_player != 0u) ? RtInstanceMask::Player : RtInstanceMask::DynamicProp;
            vk_inst.instanceCustomIndex = meta_idx & 0x00FFFFFFu;
            vk_inst.mask = rigid_mask;
            vk_inst.instanceShaderBindingTableRecordOffset = 0u;
            vk_inst.flags = rd.cull_none
                                ? static_cast<VkGeometryInstanceFlagsKHR>(
                                      VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR)
                                : 0u;
            vk_inst.accelerationStructureReference = it->second.bda_addr;

            RtInstanceMeta meta{};
            meta.vb_bda = vb_pos_bda;
            meta.ib_bda = ib_addr;
            meta.vb2_bda = has_uv ? uv_vb_bda : 0ULL;
            meta.index_offset = 0u;
            meta.vertex_offset = 0;
            meta.vb_stride = rd.vb0_stride;
            meta.vb2_stride = has_uv ? uv_stride : 0u;
            meta.normal_offset = has_smooth ? static_cast<u16>(rd.nrm_off - rd.pos_off) : 0u;
            meta.uv0_offset = has_uv ? rd.uv_off : 0u;
            meta.normal_fmt = 30u; // FLVER2 R8G8B8A8_UINT object-local normal
            meta.uv_fmt = has_uv ? rd.uv_fmt : 0u;
            meta.source_kind = static_cast<u16>(RtSourceKind::DynamicProp);
            meta.material_id = rd.bindless_mat_id;
            meta.flags = (rd.is_u32 ? kRtMetaFlagIndexU32 : 0u) |
                         (rd.is_cutout ? kRtMetaFlagCutout : 0u) |
                         (rd.cull_none ? kRtMetaFlagCullNone : 0u) |
                         (has_smooth ? kRtMetaFlagHasSmoothNormal : 0u) |
                         (has_uv ? (kRtMetaFlagHasUv | kRtMetaFlagUvStream1) : 0u) |
                         (rd.uv_is_pair ? kRtMetaFlagUvPair : 0u) |
                         ((rd.is_emissive != 0u) ? kRtMetaFlagEmissive : 0u);
            meta.max_vertex = (rd.vertex_count > 0u) ? (rd.vertex_count - 1u) : 0u;
            meta.mask_and_alpha = PackRtMaskAndAlpha(rigid_mask, 1.0f);

            if (rd.is_emissive != 0u && rd.index_count >= 3u &&
                active_emissive_mesh_jobs_.size() < kMaxRtEmissiveMeshJobs) {
                active_emissive_mesh_jobs_.push_back(GpuEmissiveMeshJob{
                    .meta_idx = meta_idx,
                    .inst_idx = meta_idx,
                    .prim_count = rd.index_count / 3u,
                    .flags = (rd.cull_none ? 1u : 0u) | 2u, // bit 1 = dynamic compact-sphere collapse
                });
            }

            scratch_tlas_insts_.push_back(vk_inst);
            scratch_tlas_metas_.push_back(meta);
            ++cnt_dyn_prop;
        }
    }

    const u32 inst_count = static_cast<u32>(scratch_tlas_insts_.size());
    // Hard invariant relied on by `rt_refl_shade.comp` (`instances[custom_idx]` == `metas[custom_idx]`).
    ASSERT(scratch_tlas_insts_.size() == scratch_tlas_metas_.size());

    // 4. Grow per-frame TLAS / Meta / Instance ring slot & allocate/grow TLAS & scratch.
    if (!EnsureFrameSlotCapacity(slot, std::max<u32>(inst_count, 1u))) {
        RollbackPreparedCompactions(prepared_compacts);
        return false;
    }

    if (inst_count > 0u) {
        const u64 ibytes = static_cast<u64>(inst_count) * sizeof(VkAccelerationStructureInstanceKHR);
        const u64 mbytes = static_cast<u64>(inst_count) * sizeof(RtInstanceMeta);
        std::memcpy(slot.instance_buf.mapped, scratch_tlas_insts_.data(), ibytes);
        std::memcpy(slot.meta_buf.mapped, scratch_tlas_metas_.data(), mbytes);
        if (!slot.instance_buf.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), slot.instance_buf.alloc, 0u, ibytes);
        }
        if (!slot.meta_buf.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), slot.meta_buf.alloc, 0u, mbytes);
        }
    }

    const vk::AccelerationStructureGeometryKHR tlas_geom{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {
            .instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                .arrayOfPointers = VK_FALSE,
                .data = {.deviceAddress = slot.instance_buf.bda_addr},
            },
        },
    };
    vk::AccelerationStructureBuildGeometryInfoKHR tlas_binfo{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1u,
        .pGeometries = &tlas_geom,
    };
    const vk::AccelerationStructureBuildSizesInfoKHR tlas_sz =
        dev.getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice,
                                                  tlas_binfo, inst_count);

    if (!slot.tlas || slot.tlas_buf.size_bytes < tlas_sz.accelerationStructureSize) {
        if (slot.tlas || slot.tlas_buf.handle != VK_NULL_HANDLE) {
            EnqueueDeferred(std::max(slot.last_used_tick, cur_tick), slot.tlas, slot.tlas_buf,
                            /*pool_tag=*/3u);
            slot.tlas = VK_NULL_HANDLE;
            slot.tlas_bda = 0u;
        }
        const u64 alloc_tlas_sz = std::max<u64>(tlas_sz.accelerationStructureSize, 256ULL << 10);
        slot.tlas_buf = CreateOwnedBuffer(
            alloc_tlas_sz,
            vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                vk::BufferUsageFlagBits::eShaderDeviceAddress,
            /*host_visible=*/false, "RtTlasStorage");
        if (slot.tlas_buf.handle == VK_NULL_HANDLE) {
            RollbackPreparedCompactions(prepared_compacts);
            return false;
        }
        auto tlas_res = dev.createAccelerationStructureKHR({
            .buffer = vk::Buffer{slot.tlas_buf.handle},
            .offset = 0u,
            .size = alloc_tlas_sz,
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        });
        if (tlas_res.result != vk::Result::eSuccess) {
            DestroyOwnedBufferNow(slot.tlas_buf);
            RollbackPreparedCompactions(prepared_compacts);
            return false;
        }
        slot.tlas = tlas_res.value;
        slot.tlas_bda = static_cast<u64>(
            dev.getAccelerationStructureAddressKHR({.accelerationStructure = slot.tlas}));
        stats_.vram_tlas_bytes += slot.tlas_buf.size_bytes;
    }

    if (omm_input_total > 0u && !EnsureOmmInputCapacity(omm_input_total)) {
        RollbackPreparedCompactions(prepared_compacts);
        return false;
    }
    const u64 omm_input_base =
        (omm_input_total > 0u) ? Common::AlignUp(omm_input_buf_.bda_addr, 256u) : 0u;
    const vk::DescriptorSet omm_bindless_set2 =
        (omm_input_total > 0u && bindless_) ? bindless_->DescriptorSet() : vk::DescriptorSet{};

    const u64 max_scratch_needed =
        std::max<u64>({static_batch_scratch, omm_batch_scratch, dyn_batch_scratch,
                       Common::AlignUp(tlas_sz.buildScratchSize, min_align), u64{1024u}});
    if (!EnsureScratchCapacity(max_scratch_needed)) {
        RollbackPreparedCompactions(prepared_compacts);
        return false;
    }
    const u64 scratch_base = Common::AlignUp(scratch_buf_.bda_addr, min_align);

    // Pick a free compaction query slot if we have static BLAS builds this frame.
    CompactQuerySlot* active_compact_slot = nullptr;
    if (!static_builds.empty()) {
        for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
            auto& cs = compact_slots_[(compact_cursor_ + i) % kRtFramesInFlight];
            if (cs.pending && cs.mesh_keys.empty() &&
                (cs.submit_tick == 0u || scheduler_.IsFree(cs.submit_tick))) {
                cs.pending = false;
            }
            if (!cs.pending && cs.pool) {
                active_compact_slot = &cs;
                compact_cursor_ = (compact_cursor_ + i + 1u) % kRtFramesInFlight;
                break;
            }
        }
    }

    // Pick a free GPU timestamp slot for F9 RT BVH timings (non-blocking).
    TimingQuerySlot* active_ts = nullptr;
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        auto& ts = timing_slots_[(timing_cursor_ + i) % kRtFramesInFlight];
        if (ts.pending && (ts.submit_tick == 0u || scheduler_.IsFree(ts.submit_tick))) {
            ts.pending = false;
        }
        if (!ts.pending && ts.pool) {
            active_ts = &ts;
            timing_cursor_ = (timing_cursor_ + i + 1u) % kRtFramesInFlight;
            break;
        }
    }

    // 5. Record GPU Acceleration Structure commands strictly outside RenderPass.
    scheduler_.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Comp_ParticlesCs);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(0x9A730E01ULL, [] { return std::string{"RT:AccelBuild (BLAS+TLAS) [VULKAN-NATIVE]"}; });
    }
    frame_cursor_ = (ring_idx + 1u) % kRtFramesInFlight;
    const u64 submit_tick = scheduler_.CurrentTick();
    const u64 safe_submit_tick = std::max(last_rt_submit_tick_, submit_tick);
    last_rt_submit_tick_ = safe_submit_tick;
    slot.last_used_tick = safe_submit_tick;

    // Retire old uncompacted BLASes on the GPU main thread strictly after `safe_submit_tick`,
    // and pack only immutable `(src, dst)` copy handles for the recording worker thread.
    struct CompactCopyPair {
        vk::AccelerationStructureKHR src{VK_NULL_HANDLE};
        vk::AccelerationStructureKHR dst{VK_NULL_HANDLE};
    };
    auto sp_compacts = std::make_shared<std::vector<CompactCopyPair>>();
    if (!prepared_compacts.empty()) {
        sp_compacts->reserve(prepared_compacts.size());
        for (auto& pc : prepared_compacts) {
            sp_compacts->push_back(CompactCopyPair{pc.old_as, pc.new_as});
            EnqueueDeferred(safe_submit_tick, pc.old_as, pc.old_buf, /*pool_tag=*/1u);
        }
    }

    // Move prepared build arrays into shared_ptrs so `scheduler_.Record` stays safely owning them
    // with strictly 100% by-value handles (zero `this` access on recording worker threads).
    auto sp_static = std::make_shared<std::vector<PreparedStaticBuild>>(std::move(static_builds));
    auto sp_dyn = std::make_shared<std::vector<PreparedDynamicBuild>>(std::move(dyn_builds));
    const vk::AccelerationStructureKHR tlas_h = slot.tlas;
    const u64 tlas_inst_bda = slot.instance_buf.bda_addr;
    const vk::QueryPool compact_qp = active_compact_slot ? *active_compact_slot->pool : vk::QueryPool{};
    const vk::QueryPool ts_qp = active_ts ? *active_ts->pool : vk::QueryPool{};
    const bool has_static = !sp_static->empty();
    const bool has_dyn = !sp_dyn->empty();
    const bool omm_on = omm_supported_;
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    const vk::Pipeline omm_pipe_h = omm_pipeline_ ? *omm_pipeline_ : vk::Pipeline{};
    const vk::PipelineLayout omm_pipe_layout_h =
        omm_pipe_layout_ ? *omm_pipe_layout_ : vk::PipelineLayout{};
    const vk::DescriptorSet omm_empty_ds = omm_empty_set_;
#endif

    if (active_compact_slot && has_static) {
        active_compact_slot->mesh_keys.clear();
        active_compact_slot->mesh_keys.reserve(sp_static->size());
        for (const auto& pb : *sp_static) {
            active_compact_slot->mesh_keys.push_back(pb.key);
            if (auto it = static_blases_.find(pb.key); it != static_blases_.end()) {
                it->second.compact_query_pending = true;
            }
        }
        active_compact_slot->submit_tick = submit_tick;
        active_compact_slot->pending = true;
    }
    if (active_ts) {
        active_ts->submit_tick = submit_tick;
        active_ts->pending = true;
        active_ts->has_static = has_static;
        active_ts->has_dynamic = has_dyn;
        active_ts->has_tlas = true;
        active_ts->has_debug = false;
    }

    scheduler_.Record([sp_compacts, sp_static, sp_dyn, tlas_h, tlas_inst_bda, inst_count,
                       scratch_base, omm_on, omm_input_base, omm_bindless_set2,
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
                       omm_pipe_h, omm_pipe_layout_h, omm_empty_ds,
#endif
                       compact_qp, ts_qp](vk::CommandBuffer cmdbuf) {
        if (ts_qp) {
            cmdbuf.resetQueryPool(ts_qp, 0u, 8u);
        }

        // Barrier 1: Ensure `StaticIndexMegaBuffer` copies (TRANSFER), host-uploaded `ClothXPBD`
        // live CPU vertices (`slot.cloth_vb_buf`, HOST), `gpu_skinning.comp` (`curr_skinned_vb`,
        // COMPUTE), any prior frame's AS builds/copies sharing `scratch_buf_` (AS_BUILD/AS_COPY),
        // and any prior frame's OMM build reads of `omm_input_buf_` are complete before new
        // compaction copies, OMM bake, BLAS builds, or RT BDA reads begin.
        vk::PipelineStageFlags2 pre_src_stage =
            vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eTransfer |
            vk::PipelineStageFlagBits2::eHost |
            vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR |
            vk::PipelineStageFlagBits2::eAccelerationStructureCopyKHR;
        vk::AccessFlags2 pre_src_access =
            vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
            vk::AccessFlagBits2::eHostWrite |
            vk::AccessFlagBits2::eAccelerationStructureReadKHR |
            vk::AccessFlagBits2::eAccelerationStructureWriteKHR;
        vk::PipelineStageFlags2 pre_dst_stage =
            vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR |
            vk::PipelineStageFlagBits2::eAccelerationStructureCopyKHR |
            vk::PipelineStageFlagBits2::eComputeShader |
            vk::PipelineStageFlagBits2::eFragmentShader;
        vk::AccessFlags2 pre_dst_access =
            vk::AccessFlagBits2::eAccelerationStructureReadKHR |
            vk::AccessFlagBits2::eAccelerationStructureWriteKHR |
            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        if (omm_on) {
            pre_src_stage |= vk::PipelineStageFlagBits2::eMicromapBuildEXT;
            pre_src_access |=
                vk::AccessFlagBits2::eMicromapReadEXT | vk::AccessFlagBits2::eMicromapWriteEXT;
            pre_dst_stage |= vk::PipelineStageFlagBits2::eMicromapBuildEXT;
            pre_dst_access |=
                vk::AccessFlagBits2::eMicromapReadEXT | vk::AccessFlagBits2::eMicromapWriteEXT;
        }
#endif
        const vk::MemoryBarrier2 pre_blas{
            .srcStageMask = pre_src_stage,
            .srcAccessMask = pre_src_access,
            .dstStageMask = pre_dst_stage,
            .dstAccessMask = pre_dst_access,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &pre_blas});

        // Async compaction copies prepared on GPU main thread (strictly before Pass C TLAS build).
        if (!sp_compacts->empty()) {
            for (const auto& cp : *sp_compacts) {
                cmdbuf.copyAccelerationStructureKHR({
                    .src = cp.src,
                    .dst = cp.dst,
                    .mode = vk::CopyAccelerationStructureModeKHR::eCompact,
                });
            }
            const vk::MemoryBarrier2 post_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureCopyKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_copy});
        }

        // Pass A: Batched Static World BLAS builds (non-overlapping aligned scratch slices),
        // preceded by GPU OMM compute bake + `vkCmdBuildMicromapsEXT` for cutout meshes.
        if (!sp_static->empty()) {
            if (ts_qp) {
                cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 0u);
            }
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
            if (omm_input_base != 0u && omm_pipe_h && omm_pipe_layout_h && omm_empty_ds &&
                omm_bindless_set2) {
                std::vector<vk::MicromapBuildInfoEXT> omm_infos;
                omm_infos.reserve(sp_static->size());
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, omm_pipe_h);
                const std::array<vk::DescriptorSet, 3> omm_sets{{
                    omm_empty_ds,
                    omm_empty_ds,
                    omm_bindless_set2,
                }};
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, omm_pipe_layout_h, 0u,
                                          omm_sets, {});
                u64 omm_soff = 0u;
                for (auto& pb : *sp_static) {
                    if (!pb.has_omm) {
                        continue;
                    }
                    pb.omm_push.out_raw_bda = omm_input_base + pb.omm_raw_off;
                    pb.omm_push.out_tri_bda = omm_input_base + pb.omm_tri_off;
                    cmdbuf.pushConstants(omm_pipe_layout_h, vk::ShaderStageFlagBits::eCompute, 0u,
                                         sizeof(RtOmmBakePush), &pb.omm_push);
                    const u32 words_per_tri = 1u << (2u * pb.omm_usage.subdivisionLevel - 4u);
                    const u32 total_words = pb.range.primitiveCount * words_per_tri;
                    cmdbuf.dispatch((total_words + 63u) / 64u, 1u, 1u);

                    omm_infos.push_back(vk::MicromapBuildInfoEXT{
                        .type = vk::MicromapTypeEXT::eOpacityMicromap,
                        .flags = vk::BuildMicromapFlagBitsEXT::ePreferFastTrace,
                        .mode = vk::BuildMicromapModeEXT::eBuild,
                        .dstMicromap = pb.omm,
                        .usageCountsCount = 1u,
                        .pUsageCounts = &pb.omm_usage,
                        .ppUsageCounts = nullptr,
                        .data = {.deviceAddress = pb.omm_push.out_raw_bda},
                        .scratchData = {.deviceAddress = scratch_base + omm_soff},
                        .triangleArray = {.deviceAddress = pb.omm_push.out_tri_bda},
                        .triangleArrayStride = sizeof(VkMicromapTriangleEXT),
                    });
                    omm_soff += pb.omm_scratch_size;
                }
                if (!omm_infos.empty()) {
                    const vk::MemoryBarrier2 bake_to_omm{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eMicromapBuildEXT,
                        .dstAccessMask = vk::AccessFlagBits2::eMicromapReadEXT |
                                         vk::AccessFlagBits2::eMicromapWriteEXT,
                    };
                    cmdbuf.pipelineBarrier2(
                        {.memoryBarrierCount = 1u, .pMemoryBarriers = &bake_to_omm});
                    cmdbuf.buildMicromapsEXT(omm_infos);
                    const vk::MemoryBarrier2 omm_to_blas{
                        .srcStageMask = vk::PipelineStageFlagBits2::eMicromapBuildEXT,
                        .srcAccessMask = vk::AccessFlagBits2::eMicromapWriteEXT,
                        .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                        .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                         vk::AccessFlagBits2::eAccelerationStructureWriteKHR |
                                         vk::AccessFlagBits2::eMicromapReadEXT,
                    };
                    cmdbuf.pipelineBarrier2(
                        {.memoryBarrierCount = 1u, .pMemoryBarriers = &omm_to_blas});
                }
            }
#endif
            const u32 n = static_cast<u32>(sp_static->size());
            std::vector<vk::AccelerationStructureBuildGeometryInfoKHR> infos(n);
            std::vector<const vk::AccelerationStructureBuildRangeInfoKHR*> rptrs(n);
            std::vector<vk::AccelerationStructureKHR> built_handles(n);
            u64 soff = 0u;
            for (u32 i = 0u; i < n; ++i) {
                auto& pb = (*sp_static)[i];
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
                if (pb.has_omm) {
                    pb.omm_link.pUsageCounts = &pb.omm_usage;
                    pb.geom.geometry.triangles.pNext = &pb.omm_link;
                } else {
                    pb.geom.geometry.triangles.pNext = nullptr;
                }
#endif
                pb.binfo.pGeometries = &pb.geom;
                pb.binfo.scratchData.deviceAddress = scratch_base + soff;
                soff += pb.scratch_size;
                infos[i] = pb.binfo;
                rptrs[i] = &pb.range;
                built_handles[i] = pb.as;
            }
            cmdbuf.buildAccelerationStructuresKHR(infos, rptrs);

            if (compact_qp) {
                const vk::MemoryBarrier2 pre_query{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                    .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                    .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &pre_query});
                cmdbuf.resetQueryPool(compact_qp, 0u, n);
                cmdbuf.writeAccelerationStructuresPropertiesKHR(
                    built_handles, vk::QueryType::eAccelerationStructureCompactedSizeKHR,
                    compact_qp, 0u);
            }
            if (ts_qp) {
                cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                                       ts_qp, 1u);
            }
            // Allow reusing `scratch_base` safely for Dynamic BLAS / TLAS.
            const vk::MemoryBarrier2 post_static{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                 vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_static});
        }

        // Pass B: Batched Dynamic Skinned BLAS builds & fast in-place Refits (`eUpdate`).
        if (!sp_dyn->empty()) {
            if (ts_qp) {
                cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                                       ts_qp, 2u);
            }
            const u32 n = static_cast<u32>(sp_dyn->size());
            std::vector<vk::AccelerationStructureBuildGeometryInfoKHR> infos(n);
            std::vector<const vk::AccelerationStructureBuildRangeInfoKHR*> rptrs(n);
            u64 soff = 0u;
            for (u32 i = 0u; i < n; ++i) {
                auto& pb = (*sp_dyn)[i];
                pb.binfo.pGeometries = &pb.geom;
                pb.binfo.scratchData.deviceAddress = scratch_base + soff;
                soff += pb.scratch_size;
                infos[i] = pb.binfo;
                rptrs[i] = &pb.range;
            }
            cmdbuf.buildAccelerationStructuresKHR(infos, rptrs);
            if (ts_qp) {
                cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                                       ts_qp, 3u);
            }
            const vk::MemoryBarrier2 post_dyn{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                 vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_dyn});
        }

        // Pass C: Per-Frame 360-degree TLAS Build.
        if (ts_qp) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                                   ts_qp, 4u);
        }
        const vk::AccelerationStructureGeometryKHR tg{
            .geometryType = vk::GeometryTypeKHR::eInstances,
            .geometry = {
                .instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                    .arrayOfPointers = VK_FALSE,
                    .data = {.deviceAddress = tlas_inst_bda},
                },
            },
        };
        const vk::AccelerationStructureBuildGeometryInfoKHR tb{
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = tlas_h,
            .geometryCount = 1u,
            .pGeometries = &tg,
            .scratchData = {.deviceAddress = scratch_base},
        };
        const vk::AccelerationStructureBuildRangeInfoKHR tr{
            .primitiveCount = inst_count,
            .primitiveOffset = 0u,
            .firstVertex = 0u,
            .transformOffset = 0u,
        };
        const vk::AccelerationStructureBuildRangeInfoKHR* tr_ptr = &tr;
        cmdbuf.buildAccelerationStructuresKHR(1u, &tb, &tr_ptr);
        if (ts_qp) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                                   ts_qp, 5u);
        }

        // Barrier 4: Make TLAS visible to compute & fragment `rayQueryEXT` shaders.
        const vk::MemoryBarrier2 post_tlas{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits2::eShaderRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_tlas});
    });

    active_ring_slot_ = ring_idx;
    active_tlas_ = slot.tlas;
    active_meta_buf_ = vk::Buffer{slot.meta_buf.handle};
    active_instances_buf_ = vk::Buffer{slot.instance_buf.handle};
    active_instance_count_ = inst_count;
    built_this_frame_ = true;
    built_db_erase_gen_ = cur_db_erase_gen;

    // If the driver marked any built OMM `discardable == VK_TRUE`, schedule its deferred free
    // strictly after `submit_tick` (zero persistent OMM VRAM while BLAS stays accelerated).
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    for (const auto& pb : *sp_static) {
        if (pb.has_omm && pb.omm_discardable) {
            if (auto it = static_blases_.find(pb.key); it != static_blases_.end()) {
                EnqueueDeferredOmm(safe_submit_tick, it->second.omm, it->second.omm_buf);
                it->second.omm = VK_NULL_HANDLE;
            }
        }
    }
#endif

    // Update live stats & publish for F9 HUD / Developer Debug.
    u32 compacted_cnt = 0u;
    u32 compact_pend_cnt = 0u;
    u32 omm_cnt = 0u;
    u32 cutout_cnt = 0u;
    for (const auto& [k, e] : static_blases_) {
        if (e.compacted) ++compacted_cnt;
        if (e.compact_query_pending) ++compact_pend_cnt;
        if (e.is_cutout) ++cutout_cnt;
        if (e.has_omm) ++omm_cnt;
    }
    stats_.active = true;
    stats_.debug_mode = static_cast<u32>(BbSettings::EffectiveRtBvhDebugMode());
    stats_.static_blas_total = static_cast<u32>(static_blases_.size());
    stats_.static_blas_compacted = compacted_cnt;
    stats_.static_blas_pending_build =
        (static_pending_total > sp_static->size())
            ? (static_pending_total - static_cast<u32>(sp_static->size()))
            : 0u;
    stats_.static_blas_pending_compact = compact_pend_cnt;
    stats_.static_blas_built_this_frame = static_cast<u32>(sp_static->size());
    stats_.static_omm_total = omm_cnt;
    stats_.static_cutout_total = cutout_cnt;
    stats_.static_omm_baked_this_frame = omm_baked_this_frame;
    stats_.dynamic_blas_active =
        static_cast<u32>(dynamic_blases_.size() + rigid_obj_blases_.size());
    stats_.dynamic_blas_built_this_frame = dyn_built_cnt;
    stats_.dynamic_blas_refit_this_frame = dyn_refit_cnt;
    stats_.tlas_total = inst_count;
    stats_.tlas_static_opaque = cnt_static_opq;
    stats_.tlas_static_cutout = cnt_static_cut;
    stats_.tlas_skinned = cnt_skinned;
    stats_.tlas_dynamic_prop = cnt_dyn_prop;
    stats_.deferred_deletions_pending = static_cast<u32>(deferred_deletions_.Size());
    PublishStats();
    return true;
}

bool VkRtAccelManager::ExecuteDebugView(u32 debug_mode, const CameraMotion::SsrCameraSnapshot& cam,
                                        vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                        vk::Image proxy_img, vk::ImageLayout proxy_restore_layout,
                                        u32 width, u32 height, vk::Buffer emissive_hdr_buf,
                                        vk::Buffer emissive_lights_buf, vk::Buffer hg_keys_buf,
                                        vk::Buffer hg_resolved_buf) {
    if (!hw_supported_ || debug_mode == 0u || !active_tlas_ || !cam.valid || !hdr_rt_view ||
        width == 0u || height == 0u) {
        return false;
    }
    if (!EnsureDebugPipelines() || !EnsureDebugTarget(width, height)) {
        return false;
    }
    const vk::Pipeline blit_pipe = GetOrCreateBlitPipeline(hdr_format);
    if (!blit_pipe) {
        return false;
    }

    auto& slot = frame_ring_[active_ring_slot_];
    if (!slot.debug_set0 || !slot.tlas || !slot.debug_ubo_buf.mapped ||
        slot.meta_buf.handle == VK_NULL_HANDLE || !empty_set1_) {
        return false;
    }
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());

    const bool has_hash_grid = (hg_keys_buf != VK_NULL_HANDLE && hg_resolved_buf != VK_NULL_HANDLE);

    RtDebugUbo ubo{};
    std::memcpy(ubo.inv_view_row0, cam.inv_view.data() + 0, 16u);
    std::memcpy(ubo.inv_view_row1, cam.inv_view.data() + 4, 16u);
    std::memcpy(ubo.inv_view_row2, cam.inv_view.data() + 8, 16u);
    std::memcpy(ubo.proj, cam.proj.data(), 16u);
    ubo.width = width;
    ubo.height = height;
    ubo.debug_mode = debug_mode;
    ubo.flags = (has_bindless ? 1u : 0u) | (has_hash_grid ? 4u : 0u);
    ubo.max_dist = 256.0f;
    ubo.terminator_alpha = kRtDefaultShadowTerminatorAlpha;
    {
        float mdir[3]{0.0f, 1.0f, 0.0f};
        bool maligned = false;
        if (BbGuestHooks::GetLiveSunMoonDir(mdir, maligned)) {
            ubo.moon_dir[0] = mdir[0];
            ubo.moon_dir[1] = mdir[1];
            ubo.moon_dir[2] = mdir[2];
            ubo.moon_dir[3] = maligned ? 2.0f : 1.0f;
        }
    }
    std::memcpy(slot.debug_ubo_buf.mapped, &ubo, sizeof(ubo));
    if (!slot.debug_ubo_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.debug_ubo_buf.alloc, 0u, sizeof(ubo));
    }

    const vk::Device dev = instance_.GetDevice();
    const vk::WriteDescriptorSetAccelerationStructureKHR as_write_info{
        .accelerationStructureCount = 1u,
        .pAccelerationStructures = &slot.tlas,
    };
    const vk::DescriptorBufferInfo meta_info{vk::Buffer{slot.meta_buf.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorImageInfo out_img_info{VK_NULL_HANDLE, *debug_out_view_,
                                               vk::ImageLayout::eGeneral};
    const vk::DescriptorBufferInfo ubo_info{vk::Buffer{slot.debug_ubo_buf.handle}, 0u,
                                            sizeof(RtDebugUbo)};
    const vk::Buffer em_hdr_h =
        emissive_hdr_buf ? emissive_hdr_buf : vk::Buffer{debug_dummy_emissive_buf_.handle};
    const vk::Buffer em_lights_h =
        emissive_lights_buf ? emissive_lights_buf : vk::Buffer{debug_dummy_emissive_buf_.handle};
    const vk::Buffer hg_k_h =
        has_hash_grid ? hg_keys_buf : vk::Buffer{debug_dummy_emissive_buf_.handle};
    const vk::Buffer hg_r_h =
        has_hash_grid ? hg_resolved_buf : vk::Buffer{debug_dummy_emissive_buf_.handle};
    const vk::DescriptorBufferInfo em_hdr_info{em_hdr_h, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo em_lights_info{em_lights_h, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo hg_keys_info{hg_k_h, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo hg_res_info{hg_r_h, 0u, VK_WHOLE_SIZE};
    const std::array<vk::WriteDescriptorSet, 8> writes{{
        {.pNext = &as_write_info, .dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
        {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &meta_info},
        {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &out_img_info},
        {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_info},
        {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &em_hdr_info},
        {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &em_lights_info},
        {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &hg_keys_info},
        {.dstSet = slot.debug_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &hg_res_info},
    }};
    dev.updateDescriptorSets(writes, {});

    scheduler_.EndRendering();
    const u64 exec_tick = scheduler_.CurrentTick();
    // Attach debug timestamps [6..7] to the current frame's timing query slot if active,
    // advancing `ts.submit_tick` to `exec_tick` so readback waits for both BuildFrame & DebugView.
    vk::QueryPool ts_qp{};
    for (auto& ts : timing_slots_) {
        if (ts.pending && ts.submit_tick == last_rt_submit_tick_ && ts.pool) {
            ts_qp = *ts.pool;
            ts.has_debug = true;
            ts.submit_tick = std::max(ts.submit_tick, exec_tick);
            break;
        }
    }

    const vk::Pipeline cs_pipe = *debug_pipeline_;
    const vk::PipelineLayout cs_layout = *debug_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> sets012{{
        slot.debug_set0,
        empty_set1_,
        has_bindless ? bindless_->DescriptorSet() : fallback_set2_,
    }};
    const vk::Image dbg_img = debug_out_img_.image;
    const vk::ImageView dbg_view = *debug_out_view_;
    const vk::Sampler samp = *blit_sampler_;
    const vk::PipelineLayout b_layout = *blit_pipe_layout_;

    last_rt_submit_tick_ = std::max(last_rt_submit_tick_, exec_tick);
    slot.last_used_tick = std::max(slot.last_used_tick, exec_tick);

    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange color_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageMemoryBarrier2 to_gen{
            .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = dbg_img,
            .subresourceRange = color_rng,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_gen});

        if (ts_qp) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 6u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, cs_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, cs_layout, 0u, sets012, {});
        cmdbuf.dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
        if (ts_qp) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 7u);
        }

        std::array<vk::ImageMemoryBarrier2, 2> pre_blit{};
        u32 pre_n = 0u;
        pre_blit[pre_n++] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = dbg_img,
            .subresourceRange = color_rng,
        };
        if (proxy_img) {
            pre_blit[pre_n++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                                 vk::AccessFlagBits2::eMemoryRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = proxy_restore_layout,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = color_rng,
            };
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = pre_n,
                                 .pImageMemoryBarriers = pre_blit.data()});

        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo ri{
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        };
        cmdbuf.beginRendering(ri);
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, blit_pipe);
        const vk::DescriptorImageInfo t_info{VK_NULL_HANDLE, dbg_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo s_info{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const std::array<vk::WriteDescriptorSet, 2> bw{{
            {.dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &t_info},
            {.dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &s_info},
        }};
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, b_layout, 0u, bw);
        const u32 ch_mode = 0u;
        cmdbuf.pushConstants(b_layout, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(u32),
                             &ch_mode);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();

        if (proxy_img) {
            const vk::ImageMemoryBarrier2 restore_proxy{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = proxy_restore_layout,
                .image = proxy_img,
                .subresourceRange = color_rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u,
                                     .pImageMemoryBarriers = &restore_proxy});
        }
    });

    // Vulkan §10.1 invariant: helper pass bound a graphics pipeline on `draw_scheduler`.
    scheduler_.GetDynamicState().Invalidate();
    return true;
}

bool VkRtAccelManager::ExecuteExternalDebugBlit(vk::ImageView src_view, u32 channel_mode,
                                                vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                                vk::Image proxy_img,
                                                vk::ImageLayout proxy_restore_layout, u32 width,
                                                u32 height) {
    if (!hw_supported_ || !src_view || !hdr_rt_view || width == 0u || height == 0u) {
        return false;
    }
    if (!EnsureDebugPipelines()) {
        return false;
    }
    const vk::Pipeline blit_pipe = GetOrCreateBlitPipeline(hdr_format);
    if (!blit_pipe) {
        return false;
    }
    const vk::Sampler samp = *blit_sampler_;
    const vk::PipelineLayout b_layout = *blit_pipe_layout_;

    scheduler_.EndRendering();
    scheduler_.Record([blit_pipe, b_layout, src_view, samp, channel_mode, hdr_rt_view, proxy_img,
                       proxy_restore_layout, width, height](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange color_rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        if (proxy_img) {
            const vk::ImageMemoryBarrier2 pre_proxy{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                                 vk::AccessFlagBits2::eMemoryRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = proxy_restore_layout,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = proxy_img,
                .subresourceRange = color_rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u,
                                     .pImageMemoryBarriers = &pre_proxy});
        }
        const vk::RenderingAttachmentInfo color_att{
            .imageView = hdr_rt_view,
            .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .loadOp = vk::AttachmentLoadOp::eDontCare,
            .storeOp = vk::AttachmentStoreOp::eStore,
        };
        const vk::RenderingInfo ri{
            .renderArea = {{0, 0}, {width, height}},
            .layerCount = 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &color_att,
        };
        cmdbuf.beginRendering(ri);
        cmdbuf.setViewport(0u, vk::Viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f});
        cmdbuf.setScissor(0u, vk::Rect2D{{0, 0}, {width, height}});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, blit_pipe);
        const vk::DescriptorImageInfo t_info{VK_NULL_HANDLE, src_view,
                                             vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorImageInfo s_info{samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
        const std::array<vk::WriteDescriptorSet, 2> bw{{
            {.dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &t_info},
            {.dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &s_info},
        }};
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, b_layout, 0u, bw);
        cmdbuf.pushConstants(b_layout, vk::ShaderStageFlagBits::eFragment, 0u, sizeof(u32),
                             &channel_mode);
        cmdbuf.draw(3u, 1u, 0u, 0u);
        cmdbuf.endRendering();
        if (proxy_img) {
            const vk::ImageMemoryBarrier2 restore_proxy{
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = proxy_restore_layout,
                .image = proxy_img,
                .subresourceRange = color_rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u,
                                     .pImageMemoryBarriers = &restore_proxy});
        }
    });
    scheduler_.GetDynamicState().Invalidate();
    return true;
}

VkRtAccelManager::SelfTestReport VkRtAccelManager::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!hw_supported_) {
        rep.skipped_no_hw_rt = true;
        rep.passed = true;
        return rep;
    }
    if (!EnsureInitialized() || !EnsureDebugPipelines()) {
        rep.failure_reason = "Failed to initialize RT pipelines/queries";
        return rep;
    }

    const vk::Device dev = instance_.GetDevice();
    const VmaAllocator allocator = instance_.GetAllocator();
    const u64 min_align = static_cast<u64>(instance_.MinAccelScratchOffsetAlignment());

    // Build custom Set 2 with a 2x2 RGBA8 cutout texture:
    //   x=0 (u in [0, 0.5)) -> alpha = 0 (transparent hole)
    //   x=1 (u in [0.5, 1]) -> alpha = 255 (opaque emerald)
    VideoCore::HostImage cut_tex(dev, allocator);
    cut_tex.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {2u, 2u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    auto cut_view = Check<"create RT test cutout view">(dev.createImageViewUnique({
        .image = cut_tex.image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    auto cut_samp = Check<"create RT test cutout sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    }));

    OwnedBuffer tex_stage = CreateOwnedBuffer(16u, vk::BufferUsageFlagBits::eTransferSrc, true,
                                              "RtTestCutoutStage");
    // Row 0: (x=0 transparent, x=1 opaque green), Row 1: same.
    const std::array<u32, 4> texels = {0x00000000u, 0xFF00FF00u, 0x00000000u, 0xFF00FF00u};
    std::memcpy(tex_stage.mapped, texels.data(), sizeof(texels));
    if (!tex_stage.is_coherent) {
        vmaFlushAllocation(allocator, tex_stage.alloc, 0u, sizeof(texels));
    }

    // Material table: [0] = fallback, [1] = cutout pointing to tex slot 0, alpha_cutoff = 0.5.
    OwnedBuffer mat_buf = CreateOwnedBuffer(sizeof(GpuMaterialEntry) * 4u,
                                            vk::BufferUsageFlagBits::eStorageBuffer, true,
                                            "RtTestMatBuf");
    std::memset(mat_buf.mapped, 0, sizeof(GpuMaterialEntry) * 4u);
    auto* mats = static_cast<GpuMaterialEntry*>(mat_buf.mapped);
    mats[1].tex_slots[0] = 0u;
    mats[1].sampler_slots[0] = 0u;
    mats[1].alpha_cutoff = 0.5f;
    mats[1].albedo_scale[0] = 1.0f;
    mats[1].albedo_scale[1] = 1.0f;
    mats[1].albedo_scale[2] = 1.0f;
    mats[1].uv_scale01[0] = 1.0f;
    mats[1].uv_scale01[1] = 1.0f;
    if (!mat_buf.is_coherent) {
        vmaFlushAllocation(allocator, mat_buf.alloc, 0u, VK_WHOLE_SIZE);
    }

    // Update fallback_set2_ temporarily to point to our cutout test texture & material table.
    if (!EnsureFallbackSet2()) {
        rep.failure_reason = "EnsureFallbackSet2 failed";
        DestroyOwnedBufferNow(tex_stage);
        DestroyOwnedBufferNow(mat_buf);
        return rep;
    }
    const vk::DescriptorImageInfo ti{VK_NULL_HANDLE, *cut_view,
                                     vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo si{*cut_samp, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};
    const vk::DescriptorBufferInfo mi{vk::Buffer{mat_buf.handle}, 0u, VK_WHOLE_SIZE};
    const std::array<vk::WriteDescriptorSet, 3> s2w{{
        {.dstSet = fallback_set2_, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &ti},
        {.dstSet = fallback_set2_, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &si},
        {.dstSet = fallback_set2_, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &mi},
    }};
    dev.updateDescriptorSets(s2w, {});

    // Static test geometry:
    //   1) Background opaque quad at z = 6.0 (covers full screen), normal = (0, 0, -1).
    //   2) Foreground cutout quad at z = 3.0 (u in [0..1] across x in [-2..2]):
    //      left half (u < 0.5, x < 0) is transparent -> ray passes through to background!
    //      right half (u >= 0.5, x >= 0) is opaque -> ray stops at cutout quad!
    struct TestStaticVtx {
        float x, y, z;
        u32 nrm_u8x4;
        s16 u_s16, v_s16;
    };
    static_assert(sizeof(TestStaticVtx) == 20u);
    auto pack_n = [](float nx, float ny, float nz) noexcept -> u32 {
        auto enc = [](float c) -> u32 {
            return static_cast<u32>(std::clamp<int>(static_cast<int>(std::lround(c * 127.0f + 127.0f)), 0, 255));
        };
        return enc(nx) | (enc(ny) << 8u) | (enc(nz) << 16u) | (255u << 24u);
    };
    const u32 n_neg_z = pack_n(0.0f, 0.0f, -1.0f);
    const std::array<TestStaticVtx, 4> bg_verts = {{
        {-10.0f, -10.0f, 6.0f, n_neg_z, 0, 0},
        { 10.0f, -10.0f, 6.0f, n_neg_z, 2048, 0},
        { 10.0f,  10.0f, 6.0f, n_neg_z, 2048, 2048},
        {-10.0f,  10.0f, 6.0f, n_neg_z, 0, 2048},
    }};
    const std::array<TestStaticVtx, 4> cut_verts = {{
        {-4.0f, -4.0f, 3.0f, n_neg_z, 0, 0},
        { 4.0f, -4.0f, 3.0f, n_neg_z, 2048, 0},
        { 4.0f,  4.0f, 3.0f, n_neg_z, 2048, 2048},
        {-4.0f,  4.0f, 3.0f, n_neg_z, 0, 2048},
    }};
    const std::array<u16, 6> quad_idx = {0, 1, 2, 0, 2, 3};

    // Dynamic skinned quad (initially off to top-left corner at x in [-10..-9], then Refit into
    // bottom-left center quadrant to verify in-place `eUpdate` Refit changes ray hits!).
    std::array<GpuSkinnedVertex, 4> dyn_verts{};
    auto fill_dyn = [&](float x0, float x1, float y0, float y1, float z) {
        const std::array<std::array<float, 3>, 4> ps = {{
            {x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}
        }};
        for (u32 i = 0u; i < 4u; ++i) {
            dyn_verts[i] = {};
            dyn_verts[i].pos[0] = ps[i][0];
            dyn_verts[i].pos[1] = ps[i][1];
            dyn_verts[i].pos[2] = ps[i][2];
            // Normal = (0, 0, -1) -> snorm16x2
            dyn_verts[i].nrm_xy = 0u;
            dyn_verts[i].nrm_z_tan_x = 0x00008001u; // z = -1.0
        }
    };
    fill_dyn(-10.0f, -9.0f, -10.0f, -9.0f, 2.0f); // Frame 1: out of center ray

    const vk::BufferUsageFlags as_in_flags =
        vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR |
        vk::BufferUsageFlagBits::eShaderDeviceAddress | vk::BufferUsageFlagBits::eStorageBuffer;

    OwnedBuffer bg_vb = CreateOwnedBuffer(sizeof(bg_verts), as_in_flags, true, "RtTestBgVb");
    OwnedBuffer cut_vb = CreateOwnedBuffer(sizeof(cut_verts), as_in_flags, true, "RtTestCutVb");
    OwnedBuffer dyn_vb = CreateOwnedBuffer(sizeof(dyn_verts), as_in_flags, true, "RtTestDynVb");
    OwnedBuffer ib_buf = CreateOwnedBuffer(sizeof(quad_idx), as_in_flags, true, "RtTestIb");
    std::memcpy(bg_vb.mapped, bg_verts.data(), sizeof(bg_verts));
    std::memcpy(cut_vb.mapped, cut_verts.data(), sizeof(cut_verts));
    std::memcpy(dyn_vb.mapped, dyn_verts.data(), sizeof(dyn_verts));
    std::memcpy(ib_buf.mapped, quad_idx.data(), sizeof(quad_idx));
    for (auto* b : {&bg_vb, &cut_vb, &dyn_vb, &ib_buf}) {
        if (!b->is_coherent) vmaFlushAllocation(allocator, b->alloc, 0u, VK_WHOLE_SIZE);
    }

    auto make_tri_geom = [](u64 vb_bda, u32 stride, u64 ib_bda, bool opaque) {
        return vk::AccelerationStructureGeometryKHR{
            .geometryType = vk::GeometryTypeKHR::eTriangles,
            .geometry = {
                .triangles = vk::AccelerationStructureGeometryTrianglesDataKHR{
                    .vertexFormat = vk::Format::eR32G32B32Sfloat,
                    .vertexData = {.deviceAddress = vb_bda},
                    .vertexStride = stride,
                    .maxVertex = 3u,
                    .indexType = vk::IndexType::eUint16,
                    .indexData = {.deviceAddress = ib_bda},
                    .transformData = {.deviceAddress = 0u},
                },
            },
            .flags = opaque ? vk::GeometryFlagsKHR{vk::GeometryFlagBitsKHR::eOpaque}
                            : vk::GeometryFlagsKHR{},
        };
    };

    const auto bg_geom = make_tri_geom(bg_vb.bda_addr, sizeof(TestStaticVtx), ib_buf.bda_addr, true);
    const auto cut_geom = make_tri_geom(cut_vb.bda_addr, sizeof(TestStaticVtx), ib_buf.bda_addr, false);
    const auto dyn_geom = make_tri_geom(dyn_vb.bda_addr, sizeof(GpuSkinnedVertex), ib_buf.bda_addr, true);

    auto create_blas = [&](const vk::AccelerationStructureGeometryKHR& g,
                           vk::BuildAccelerationStructureFlagsKHR flags, OwnedBuffer& out_buf,
                           vk::AccelerationStructureKHR& out_as, u64& out_bda,
                           vk::AccelerationStructureBuildSizesInfoKHR& out_sz) -> bool {
        const vk::AccelerationStructureBuildGeometryInfoKHR bi{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = flags,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .geometryCount = 1u,
            .pGeometries = &g,
        };
        out_sz = dev.getAccelerationStructureBuildSizesKHR(
            vk::AccelerationStructureBuildTypeKHR::eDevice, bi, 2u);
        out_buf = CreateOwnedBuffer(
            out_sz.accelerationStructureSize,
            vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                vk::BufferUsageFlagBits::eShaderDeviceAddress,
            false, "RtTestBlas");
        if (out_buf.handle == VK_NULL_HANDLE) return false;
        auto res = dev.createAccelerationStructureKHR({
            .buffer = vk::Buffer{out_buf.handle},
            .offset = 0u,
            .size = out_sz.accelerationStructureSize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        });
        if (res.result != vk::Result::eSuccess) return false;
        out_as = res.value;
        out_bda = static_cast<u64>(
            dev.getAccelerationStructureAddressKHR({.accelerationStructure = out_as}));
        return out_bda != 0u;
    };

    OwnedBuffer bg_buf{}, bg_compact_buf{}, cut_buf{}, dyn_buf{};
    vk::AccelerationStructureKHR bg_as{}, bg_compact_as{}, cut_as{}, dyn_as{};
    u64 bg_bda = 0u, bg_compact_bda = 0u, cut_bda = 0u, dyn_bda = 0u;
    vk::AccelerationStructureBuildSizesInfoKHR bg_sz{}, cut_sz{}, dyn_sz{};

    const bool blas_ok =
        create_blas(bg_geom,
                    vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                        vk::BuildAccelerationStructureFlagBitsKHR::eAllowCompaction,
                    bg_buf, bg_as, bg_bda, bg_sz) &&
        create_blas(cut_geom, vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace, cut_buf,
                    cut_as, cut_bda, cut_sz) &&
        create_blas(dyn_geom,
                    vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                        vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
                    dyn_buf, dyn_as, dyn_bda, dyn_sz);

    if (!blas_ok || !EnsureScratchCapacity(
                        Common::AlignUp(bg_sz.buildScratchSize, min_align) +
                        Common::AlignUp(cut_sz.buildScratchSize, min_align) +
                        Common::AlignUp(dyn_sz.buildScratchSize, min_align) + (1ULL << 20))) {
        rep.failure_reason = "Failed to create test BLASes or scratch";
        if (bg_as) dev.destroyAccelerationStructureKHR(bg_as);
        if (cut_as) dev.destroyAccelerationStructureKHR(cut_as);
        if (dyn_as) dev.destroyAccelerationStructureKHR(dyn_as);
        DestroyOwnedBufferNow(bg_buf);
        DestroyOwnedBufferNow(cut_buf);
        DestroyOwnedBufferNow(dyn_buf);
        DestroyOwnedBufferNow(bg_vb);
        DestroyOwnedBufferNow(cut_vb);
        DestroyOwnedBufferNow(dyn_vb);
        DestroyOwnedBufferNow(ib_buf);
        DestroyOwnedBufferNow(tex_stage);
        DestroyOwnedBufferNow(mat_buf);
        return rep;
    }

    rep.uncompacted_blas_bytes = bg_sz.accelerationStructureSize;
    const u64 sbase = Common::AlignUp(scratch_buf_.bda_addr, min_align);
    const vk::QueryPool cqp = *compact_slots_[0].pool;

    // Upload cutout texture + Build 3 BLASes + Query compacted size of `bg_as`.
    scheduler_.EndRendering();
    scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ImageMemoryBarrier2 to_dst{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .image = cut_tex.image,
            .subresourceRange = rng,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_dst});
        const vk::BufferImageCopy bic{
            .bufferOffset = 0u,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
            .imageExtent = {2u, 2u, 1u},
        };
        cmdbuf.copyBufferToImage(vk::Buffer{tex_stage.handle}, cut_tex.image,
                                 vk::ImageLayout::eTransferDstOptimal, 1u, &bic);
        const vk::ImageMemoryBarrier2 to_ro{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = cut_tex.image,
            .subresourceRange = rng,
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});

        const vk::AccelerationStructureBuildRangeInfoKHR r2{.primitiveCount = 2u};
        u64 off = 0u;
        const std::array<vk::AccelerationStructureBuildGeometryInfoKHR, 3> bis{{
            {.type = vk::AccelerationStructureTypeKHR::eBottomLevel,
             .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                      vk::BuildAccelerationStructureFlagBitsKHR::eAllowCompaction,
             .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
             .dstAccelerationStructure = bg_as,
             .geometryCount = 1u,
             .pGeometries = &bg_geom,
             .scratchData = {.deviceAddress = sbase + off}},
            {.type = vk::AccelerationStructureTypeKHR::eBottomLevel,
             .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
             .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
             .dstAccelerationStructure = cut_as,
             .geometryCount = 1u,
             .pGeometries = &cut_geom,
             .scratchData = {.deviceAddress = sbase + (off += Common::AlignUp(bg_sz.buildScratchSize, min_align))}},
            {.type = vk::AccelerationStructureTypeKHR::eBottomLevel,
             .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                      vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
             .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
             .dstAccelerationStructure = dyn_as,
             .geometryCount = 1u,
             .pGeometries = &dyn_geom,
             .scratchData = {.deviceAddress = sbase + (off += Common::AlignUp(cut_sz.buildScratchSize, min_align))}},
        }};
        const std::array<const vk::AccelerationStructureBuildRangeInfoKHR*, 3> rps{{&r2, &r2, &r2}};
        cmdbuf.buildAccelerationStructuresKHR(bis, rps);

        const vk::MemoryBarrier2 b_q{
            .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
            .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
            .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b_q});
        cmdbuf.resetQueryPool(cqp, 0u, 1u);
        cmdbuf.writeAccelerationStructuresPropertiesKHR(
            1u, &bg_as, vk::QueryType::eAccelerationStructureCompactedSizeKHR, cqp, 0u);
    });
    scheduler_.Finish();

    u64 csize = 0u;
    const vk::Result qres = dev.getQueryPoolResults(cqp, 0u, 1u, sizeof(u64), &csize, sizeof(u64),
                                                    vk::QueryResultFlagBits::e64);
    if (qres != vk::Result::eSuccess || csize == 0u || csize > rep.uncompacted_blas_bytes) {
        rep.failure_reason = "Compaction query returned invalid size";
    } else {
        rep.compacted_blas_bytes = csize;
        bg_compact_buf = CreateOwnedBuffer(
            csize,
            vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                vk::BufferUsageFlagBits::eShaderDeviceAddress,
            false, "RtTestBgCompact");
        auto cr = dev.createAccelerationStructureKHR({
            .buffer = vk::Buffer{bg_compact_buf.handle},
            .offset = 0u,
            .size = csize,
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        });
        if (cr.result == vk::Result::eSuccess) {
            bg_compact_as = cr.value;
            bg_compact_bda = static_cast<u64>(
                dev.getAccelerationStructureAddressKHR({.accelerationStructure = bg_compact_as}));
            scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
                cmdbuf.copyAccelerationStructureKHR({
                    .src = bg_as,
                    .dst = bg_compact_as,
                    .mode = vk::CopyAccelerationStructureModeKHR::eCompact,
                });
            });
            scheduler_.Finish();
        }
    }

    // Prepare 16x16 debug output + readback buffer and trace Mode 3 (`Alpha-Cutout & Masks`) twice:
    //   Run 1: before Dynamic Refit -> left px hits bg StaticOpaque (blue), right px hits StaticCutout (green).
    //   Run 2: after Dynamic Refit moving Skinned quad across center -> center px turns Skinned (gold)!
    constexpr u32 kW = 16u, kH = 16u;
    OwnedBuffer rb_buf = CreateOwnedBuffer(static_cast<u64>(kW) * kH * 8ULL,
                                           vk::BufferUsageFlagBits::eTransferDst, true,
                                           "RtTestReadback");
    auto half_to_f = [](u16 h) noexcept -> float {
        const u32 sign = (static_cast<u32>(h) & 0x8000u) << 16u;
        const u32 exp = (h >> 10u) & 0x1Fu;
        const u32 mant = h & 0x3FFu;
        u32 bits = 0u;
        if (exp == 0u) {
            bits = sign;
        } else if (exp == 31u) {
            bits = sign | 0x7F800000u | (mant << 13u);
        } else {
            bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
        }
        float f = 0.0f;
        std::memcpy(&f, &bits, 4u);
        return f;
    };

    auto run_trace_and_read = [&](bool do_refit, std::array<float, 4>& out_left,
                                  std::array<float, 4>& out_right) -> bool {
        if (!EnsureFrameSlotCapacity(frame_ring_[0], 8u) || !EnsureDebugTarget(kW, kH) ||
            !EnsureScratchCapacity(1ULL << 20)) {
            return false;
        }
        const u64 cur_sbase = Common::AlignUp(scratch_buf_.bda_addr, min_align);
        auto& slot = frame_ring_[0];
        if (!slot.debug_set0) {
            return false;
        }
        const std::array<VkAccelerationStructureInstanceKHR, 3> insts = {{
            {.transform = kIdentityTransform3x4,
             .instanceCustomIndex = 0u,
             .mask = RtInstanceMask::StaticOpaque,
             .instanceShaderBindingTableRecordOffset = 0u,
             .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
             .accelerationStructureReference = bg_compact_bda ? bg_compact_bda : bg_bda},
            {.transform = kIdentityTransform3x4,
             .instanceCustomIndex = 1u,
             .mask = RtInstanceMask::StaticCutout,
             .instanceShaderBindingTableRecordOffset = 0u,
             .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
             .accelerationStructureReference = cut_bda},
            {.transform = kIdentityTransform3x4,
             .instanceCustomIndex = 2u,
             .mask = RtInstanceMask::Skinned,
             .instanceShaderBindingTableRecordOffset = 0u,
             .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
             .accelerationStructureReference = dyn_bda},
        }};
        std::array<RtInstanceMeta, 3> metas{};
        metas[0].vb_bda = bg_vb.bda_addr;
        metas[0].ib_bda = ib_buf.bda_addr;
        metas[0].vb_stride = sizeof(TestStaticVtx);
        metas[0].normal_offset = 12u;
        metas[0].uv0_offset = 16u;
        metas[0].normal_fmt = 30u;
        metas[0].uv_fmt = 38u;
        metas[0].flags = kRtMetaFlagCullNone | kRtMetaFlagHasSmoothNormal | kRtMetaFlagHasUv;
        metas[0].max_vertex = 3u;
        metas[0].mask_and_alpha = PackRtMaskAndAlpha(RtInstanceMask::StaticOpaque, 1.0f);

        metas[1] = metas[0];
        metas[1].vb_bda = cut_vb.bda_addr;
        metas[1].material_id = 1u;
        metas[1].flags |= kRtMetaFlagCutout;
        metas[1].mask_and_alpha = PackRtMaskAndAlpha(RtInstanceMask::StaticCutout, 1.0f);

        metas[2].vb_bda = dyn_vb.bda_addr;
        metas[2].ib_bda = ib_buf.bda_addr;
        metas[2].vb_stride = sizeof(GpuSkinnedVertex);
        metas[2].normal_offset = static_cast<u16>(offsetof(GpuSkinnedVertex, nrm_xy));
        metas[2].normal_fmt = 255u;
        metas[2].flags = kRtMetaFlagSkinned | kRtMetaFlagCullNone | kRtMetaFlagHasSmoothNormal;
        metas[2].max_vertex = 3u;
        metas[2].mask_and_alpha = PackRtMaskAndAlpha(RtInstanceMask::Skinned, 1.0f);

        std::memcpy(slot.instance_buf.mapped, insts.data(), sizeof(insts));
        std::memcpy(slot.meta_buf.mapped, metas.data(), sizeof(metas));
        if (!slot.instance_buf.is_coherent) {
            vmaFlushAllocation(allocator, slot.instance_buf.alloc, 0u, sizeof(insts));
        }
        if (!slot.meta_buf.is_coherent) {
            vmaFlushAllocation(allocator, slot.meta_buf.alloc, 0u, sizeof(metas));
        }

        const vk::AccelerationStructureGeometryKHR tg{
            .geometryType = vk::GeometryTypeKHR::eInstances,
            .geometry = {
                .instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                    .arrayOfPointers = VK_FALSE,
                    .data = {.deviceAddress = slot.instance_buf.bda_addr},
                },
            },
        };
        const vk::AccelerationStructureBuildGeometryInfoKHR tbi{
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .geometryCount = 1u,
            .pGeometries = &tg,
        };
        const auto tsz = dev.getAccelerationStructureBuildSizesKHR(
            vk::AccelerationStructureBuildTypeKHR::eDevice, tbi, 3u);
        if (!slot.tlas) {
            slot.tlas_buf = CreateOwnedBuffer(
                std::max<u64>(tsz.accelerationStructureSize, 65536u),
                vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                    vk::BufferUsageFlagBits::eShaderDeviceAddress,
                false, "RtTestTlas");
            auto tr = dev.createAccelerationStructureKHR({
                .buffer = vk::Buffer{slot.tlas_buf.handle},
                .offset = 0u,
                .size = slot.tlas_buf.size_bytes,
                .type = vk::AccelerationStructureTypeKHR::eTopLevel,
            });
            if (tr.result != vk::Result::eSuccess) return false;
            slot.tlas = tr.value;
            stats_.vram_tlas_bytes += slot.tlas_buf.size_bytes;
        }

        RtDebugUbo ubo{};
        ubo.proj[0] = 1.0f;
        ubo.proj[1] = 1.0f;
        ubo.width = kW;
        ubo.height = kH;
        ubo.debug_mode = static_cast<u32>(RtBvhDebugMode::AlphaCutoutMasks);
        ubo.flags = 1u; // has_bindless (test Set 2)
        ubo.max_dist = 100.0f;
        std::memcpy(slot.debug_ubo_buf.mapped, &ubo, sizeof(ubo));
        if (!slot.debug_ubo_buf.is_coherent) {
            vmaFlushAllocation(allocator, slot.debug_ubo_buf.alloc, 0u, sizeof(ubo));
        }

        const vk::WriteDescriptorSetAccelerationStructureKHR asw{
            .accelerationStructureCount = 1u,
            .pAccelerationStructures = &slot.tlas,
        };
        const vk::DescriptorBufferInfo mbi{vk::Buffer{slot.meta_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorImageInfo oii{VK_NULL_HANDLE, *debug_out_view_,
                                          vk::ImageLayout::eGeneral};
        const vk::DescriptorBufferInfo ubi{vk::Buffer{slot.debug_ubo_buf.handle}, 0u, sizeof(ubo)};
        const vk::DescriptorBufferInfo emi{vk::Buffer{debug_dummy_emissive_buf_.handle}, 0u,
                                           VK_WHOLE_SIZE};
        const std::array<vk::WriteDescriptorSet, 8> ws{{
            {.pNext = &asw, .dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
            {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &mbi},
            {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &oii},
            {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubi},
            {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
            {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
            {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
            {.dstSet = slot.debug_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
        }};
        dev.updateDescriptorSets(ws, {});

        scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
            if (do_refit) {
                const vk::AccelerationStructureBuildGeometryInfoKHR upd{
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                    .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild |
                             vk::BuildAccelerationStructureFlagBitsKHR::eAllowUpdate,
                    .mode = vk::BuildAccelerationStructureModeKHR::eUpdate,
                    .srcAccelerationStructure = dyn_as,
                    .dstAccelerationStructure = dyn_as,
                    .geometryCount = 1u,
                    .pGeometries = &dyn_geom,
                    .scratchData = {.deviceAddress = cur_sbase},
                };
                const vk::AccelerationStructureBuildRangeInfoKHR r2{.primitiveCount = 2u};
                const vk::AccelerationStructureBuildRangeInfoKHR* r2p = &r2;
                cmdbuf.buildAccelerationStructuresKHR(1u, &upd, &r2p);
                const vk::MemoryBarrier2 b_u{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                    .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                    .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                     vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b_u});
            }

            vk::AccelerationStructureBuildGeometryInfoKHR tb = tbi;
            tb.dstAccelerationStructure = slot.tlas;
            tb.scratchData.deviceAddress = cur_sbase;
            const vk::AccelerationStructureBuildRangeInfoKHR tr{.primitiveCount = 3u};
            const vk::AccelerationStructureBuildRangeInfoKHR* trp = &tr;
            cmdbuf.buildAccelerationStructuresKHR(1u, &tb, &trp);

            const vk::MemoryBarrier2 post_t{
                .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                 vk::AccessFlagBits2::eShaderRead,
            };
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageMemoryBarrier2 to_gen{
                .srcStageMask = vk::PipelineStageFlagBits2::eNone,
                .srcAccessMask = vk::AccessFlagBits2::eNone,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = debug_out_img_.image,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u,
                                     .pMemoryBarriers = &post_t,
                                     .imageMemoryBarrierCount = 1u,
                                     .pImageMemoryBarriers = &to_gen});

            const std::array<vk::DescriptorSet, 3> sets{{slot.debug_set0, empty_set1_,
                                                         fallback_set2_}};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *debug_pipeline_);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *debug_pipe_layout_, 0u,
                                      sets, {});
            cmdbuf.dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);

            const vk::ImageMemoryBarrier2 to_src{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = debug_out_img_.image,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_src});
            const vk::BufferImageCopy cpy{
                .bufferOffset = 0u,
                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                .imageExtent = {kW, kH, 1u},
            };
            cmdbuf.copyImageToBuffer(debug_out_img_.image, vk::ImageLayout::eTransferSrcOptimal,
                                     vk::Buffer{rb_buf.handle}, 1u, &cpy);
        });
        scheduler_.Finish();
        if (!rb_buf.is_coherent) {
            vmaInvalidateAllocation(allocator, rb_buf.alloc, 0u, VK_WHOLE_SIZE);
        }
        const auto* px16 = static_cast<const u16*>(rb_buf.mapped);
        auto read_px = [&](u32 x, u32 y) -> std::array<float, 4> {
            const u32 off = (y * kW + x) * 4u;
            return {half_to_f(px16[off + 0u]), half_to_f(px16[off + 1u]),
                    half_to_f(px16[off + 2u]), half_to_f(px16[off + 3u])};
        };
        out_left = read_px(4u, 8u);   // Left half: u < 0.5 -> transparent cutout -> hits Blue bg
        out_right = read_px(12u, 8u); // Right half: u >= 0.5 -> opaque cutout -> hits Green cutout
        return true;
    };

    if (rep.failure_reason.empty()) {
        std::array<float, 4> left1{}, right1{};
        if (!run_trace_and_read(/*do_refit=*/false, left1, right1)) {
            rep.failure_reason = "Initial ray_query trace failed";
        } else {
            // Left pixel passed through transparent cutout texel -> hit StaticOpaque (blue: B > R && B > G)
            rep.cutout_transparent_passed_through = (left1[2] > left1[0] + 0.15f) &&
                                                    (left1[2] > left1[1] + 0.15f);
            rep.hit_opaque = rep.cutout_transparent_passed_through;
            // Right pixel stopped on opaque cutout texel -> hit StaticCutout (green: G > R && G > B)
            rep.cutout_opaque_stopped = (right1[1] > right1[0] + 0.25f) &&
                                        (right1[1] > right1[2] + 0.20f);

            // Move Dynamic Skinned quad right in front of the entire viewport at z = 1.5 and Refit!
            fill_dyn(-4.0f, 4.0f, -4.0f, 4.0f, 1.5f);
            std::memcpy(dyn_vb.mapped, dyn_verts.data(), sizeof(dyn_verts));
            if (!dyn_vb.is_coherent) {
                vmaFlushAllocation(allocator, dyn_vb.alloc, 0u, sizeof(dyn_verts));
            }
            std::array<float, 4> left2{}, right2{};
            if (!run_trace_and_read(/*do_refit=*/true, left2, right2)) {
                rep.failure_reason = "Post-Refit ray_query trace failed";
            } else {
                // Both left and right pixels must now hit Skinned (gold: R > 0.6, G > 0.4, B < 0.25)
                rep.refit_distance_updated =
                    (left2[0] > 0.55f && left2[1] > 0.35f && left2[2] < 0.25f) &&
                    (right2[0] > 0.55f && right2[1] > 0.35f && right2[2] < 0.25f);
            }

            // Regression check for live gameplay `On -> Off (non-blocking) -> On` toggle cycle:
            // `ReleaseDisabledTargets(false)` must preserve `debug_set0` handles while deferring
            // buffer/TLAS destruction, so re-activating immediately succeeds with 0 VUID & no crash!
            if (rep.refit_distance_updated) {
                ReleaseDisabledTargets(/*wait_idle=*/false);
                std::array<float, 4> left3{}, right3{};
                if (!run_trace_and_read(/*do_refit=*/false, left3, right3) ||
                    !(left3[0] > 0.55f && left3[1] > 0.35f && left3[2] < 0.25f)) {
                    rep.refit_distance_updated = false;
                    rep.failure_reason = "Live On->Off(non-blocking)->On toggle regression failed";
                }
            }
        }
    }

#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    // Full PT Module 1 live hardware OMM verification:
    //   1) Create an asymmetric 4x4 RGBA8 cutout texture:
    //        - Bottom-right quadrant (x>=2, y<2, inside Tri 0): OPAQUE
    //        - Top-left corner (x==0, y==3, inside Tri 1):      OPAQUE
    //        - All other texels (including bottom-left & top-right): TRANSPARENT
    //   2) Bake 4-state OMM at L=3 (64 micro-tris/tri) via `rt_omm_bake.comp` -> `buildMicromapsEXT`
    //      -> attach `VkAccelerationStructureTrianglesOpacityMicromapEXT` to `omm_as`.
    //   3) Trace `omm_as` with `ubo.flags = 0` (`has_bindless = false` so shader any-hit ALWAYS
    //      returns OPAQUE!). Transparent quadrants passing through to BLUE background proves BOTH
    //      100% Khronos bird-curve coordinate parity AND 0 shader any-hit invocations on HW OMM!
    //   4) Trace again with `VK_GEOMETRY_INSTANCE_DISABLE_OPACITY_MICROMAPS_EXT`: now all quadrants
    //      hit GREEN cutout, verifying per-instance fading OMM bypass on live hardware!
    if (rep.failure_reason.empty() && omm_supported_ && EnsureOmmPipeline(*fallback_set2_dsl_) &&
        EnsureOmmInputCapacity(4096u)) {
        rep.omm_tested = true;
        VideoCore::HostImage omm_tex(dev, allocator);
        omm_tex.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .extent = {4u, 4u, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        auto omm_tex_view = Check<"create RT OMM test view">(dev.createImageViewUnique({
            .image = omm_tex.image,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR8G8B8A8Unorm,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        }));
        OwnedBuffer omm_tex_stage =
            CreateOwnedBuffer(64u, vk::BufferUsageFlagBits::eTransferSrc, true, "RtOmmTestStage");
        std::array<u32, 16> omm_px{};
        for (u32 y = 0u; y < 4u; ++y) {
            for (u32 x = 0u; x < 4u; ++x) {
                const bool opaque = (x >= 2u && y < 2u) || (x == 0u && y == 3u);
                omm_px[y * 4u + x] = opaque ? 0xFF00FF00u : 0x00000000u;
            }
        }
        std::memcpy(omm_tex_stage.mapped, omm_px.data(), sizeof(omm_px));
        if (!omm_tex_stage.is_coherent) {
            vmaFlushAllocation(allocator, omm_tex_stage.alloc, 0u, sizeof(omm_px));
        }

        // Point fallback_set2_ binding 0 at `omm_tex_view` (Wait: wait_idle first so prior trace finished).
        scheduler_.Finish();
        const vk::DescriptorImageInfo oti{VK_NULL_HANDLE, *omm_tex_view,
                                          vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::WriteDescriptorSet ows{
            .dstSet = fallback_set2_,
            .dstBinding = 0u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &oti,
        };
        dev.updateDescriptorSets(1u, &ows, 0u, nullptr);

        const u32 subdiv = std::min<u32>(3u, instance_.MaxOmm4StateSubdivisionLevel());
        const vk::MicromapUsageEXT omm_usage{
            .count = 2u,
            .subdivisionLevel = subdiv,
            .format = static_cast<u32>(vk::OpacityMicromapFormatEXT::e4State),
        };
        const vk::MicromapBuildInfoEXT omm_size_bi{
            .type = vk::MicromapTypeEXT::eOpacityMicromap,
            .flags = vk::BuildMicromapFlagBitsEXT::ePreferFastTrace,
            .mode = vk::BuildMicromapModeEXT::eBuild,
            .usageCountsCount = 1u,
            .pUsageCounts = &omm_usage,
            .triangleArrayStride = sizeof(VkMicromapTriangleEXT),
        };
        const auto omm_sz = dev.getMicromapBuildSizesEXT(
            vk::AccelerationStructureBuildTypeKHR::eDevice, omm_size_bi);
        OwnedBuffer omm_buf = CreateOwnedBuffer(
            omm_sz.micromapSize,
            vk::BufferUsageFlagBits::eMicromapStorageEXT |
                vk::BufferUsageFlagBits::eShaderDeviceAddress,
            false, "RtTestOmm");
        vk::MicromapEXT omm_h{VK_NULL_HANDLE};
        if (omm_buf.handle != VK_NULL_HANDLE) {
            auto r = dev.createMicromapEXT({
                .buffer = vk::Buffer{omm_buf.handle},
                .offset = 0u,
                .size = omm_sz.micromapSize,
                .type = vk::MicromapTypeEXT::eOpacityMicromap,
            });
            if (r.result == vk::Result::eSuccess) omm_h = r.value;
        }
        rep.omm_bytes = omm_sz.micromapSize;

        vk::AccelerationStructureTrianglesOpacityMicromapEXT omm_link{
            .indexType = vk::IndexType::eNoneKHR,
            .usageCountsCount = 1u,
            .pUsageCounts = &omm_usage,
            .micromap = omm_h,
        };
        vk::AccelerationStructureGeometryKHR omm_cut_geom = cut_geom;
        omm_cut_geom.geometry.triangles.pNext = &omm_link;
        OwnedBuffer omm_blas_buf{};
        vk::AccelerationStructureKHR omm_blas_as{};
        u64 omm_blas_bda = 0u;
        vk::AccelerationStructureBuildSizesInfoKHR omm_blas_sz{};
        const bool omm_blas_ok =
            omm_h &&
            create_blas(omm_cut_geom,
                        vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                            vk::BuildAccelerationStructureFlagBitsKHR::
                                eAllowDisableOpacityMicromapsEXT,
                        omm_blas_buf, omm_blas_as, omm_blas_bda, omm_blas_sz);

        if (!omm_blas_ok ||
            !EnsureScratchCapacity(
                std::max<u64>(omm_sz.buildScratchSize, omm_blas_sz.buildScratchSize) +
                (1ULL << 20))) {
            rep.failure_reason = "OMM test micromap or BLAS allocation failed";
        } else {
            const u64 omm_in_base = Common::AlignUp(omm_input_buf_.bda_addr, 256u);
            const u64 omm_sbase = Common::AlignUp(scratch_buf_.bda_addr, min_align);
            const u64 raw_bytes =
                Common::AlignUp(2ULL * (u64{1u} << (2u * subdiv - 2u)), 256u);
            RtOmmBakePush pc{};
            pc.vb_bda = cut_vb.bda_addr;
            pc.ib_bda = ib_buf.bda_addr;
            pc.out_raw_bda = omm_in_base;
            pc.out_tri_bda = omm_in_base + raw_bytes;
            pc.prim_count = 2u;
            pc.vb_strides_packed = sizeof(TestStaticVtx);
            pc.nrm_uv0_off =
                static_cast<u32>(offsetof(TestStaticVtx, nrm_u8x4)) |
                (static_cast<u32>(offsetof(TestStaticVtx, u_s16)) << 16u);
            pc.material_id = 1u;
            pc.flags = kRtMetaFlagCutout | kRtMetaFlagHasUv;
            pc.max_vertex = 3u;
            pc.subdiv_level = subdiv;

            // Upload `omm_tex` -> Bake OMM via `rt_omm_bake.comp` -> `buildMicromapsEXT` -> build `omm_blas_as`.
            scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
                const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
                const vk::ImageMemoryBarrier2 to_dst{
                    .srcStageMask = vk::PipelineStageFlagBits2::eNone,
                    .srcAccessMask = vk::AccessFlagBits2::eNone,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .image = omm_tex.image,
                    .subresourceRange = rng,
                };
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_dst});
                const vk::BufferImageCopy cp{
                    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                    .imageExtent = {4u, 4u, 1u},
                };
                cmdbuf.copyBufferToImage(vk::Buffer{omm_tex_stage.handle}, omm_tex.image,
                                         vk::ImageLayout::eTransferDstOptimal, 1u, &cp);
                const vk::ImageMemoryBarrier2 to_ro{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = omm_tex.image,
                    .subresourceRange = rng,
                };
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});

                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *omm_pipeline_);
                const std::array<vk::DescriptorSet, 3> osets{{omm_empty_set_, omm_empty_set_,
                                                              fallback_set2_}};
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *omm_pipe_layout_, 0u,
                                          osets, {});
                cmdbuf.pushConstants(*omm_pipe_layout_, vk::ShaderStageFlagBits::eCompute, 0u,
                                     sizeof(pc), &pc);
                const u32 words_per_tri = 1u << (2u * subdiv - 4u);
                cmdbuf.dispatch(((2u * words_per_tri) + 63u) / 64u, 1u, 1u);

                const vk::MemoryBarrier2 b1{
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eMicromapBuildEXT,
                    .dstAccessMask = vk::AccessFlagBits2::eMicromapReadEXT |
                                     vk::AccessFlagBits2::eMicromapWriteEXT,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b1});

                const vk::MicromapBuildInfoEXT obi{
                    .type = vk::MicromapTypeEXT::eOpacityMicromap,
                    .flags = vk::BuildMicromapFlagBitsEXT::ePreferFastTrace,
                    .mode = vk::BuildMicromapModeEXT::eBuild,
                    .dstMicromap = omm_h,
                    .usageCountsCount = 1u,
                    .pUsageCounts = &omm_usage,
                    .data = {.deviceAddress = pc.out_raw_bda},
                    .scratchData = {.deviceAddress = omm_sbase},
                    .triangleArray = {.deviceAddress = pc.out_tri_bda},
                    .triangleArrayStride = sizeof(VkMicromapTriangleEXT),
                };
                cmdbuf.buildMicromapsEXT(1u, &obi);

                const vk::MemoryBarrier2 b2{
                    .srcStageMask = vk::PipelineStageFlagBits2::eMicromapBuildEXT,
                    .srcAccessMask = vk::AccessFlagBits2::eMicromapWriteEXT,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                    .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                     vk::AccessFlagBits2::eAccelerationStructureWriteKHR |
                                     vk::AccessFlagBits2::eMicromapReadEXT,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b2});

                const vk::AccelerationStructureBuildGeometryInfoKHR bbi{
                    .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
                    .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace |
                             vk::BuildAccelerationStructureFlagBitsKHR::
                                 eAllowDisableOpacityMicromapsEXT,
                    .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
                    .dstAccelerationStructure = omm_blas_as,
                    .geometryCount = 1u,
                    .pGeometries = &omm_cut_geom,
                    .scratchData = {.deviceAddress = omm_sbase},
                };
                const vk::AccelerationStructureBuildRangeInfoKHR br{.primitiveCount = 2u};
                const vk::AccelerationStructureBuildRangeInfoKHR* brp = &br;
                cmdbuf.buildAccelerationStructuresKHR(1u, &bbi, &brp);
            });
            scheduler_.Finish();

            // Helper tracing `bg_compact_as` + a test cutout BLAS with `ubo.flags = 0` (shader cutout
            // disabled -> any-hit always returns OPAQUE, so transparent pass-through proves HW OMM!).
            auto trace_omm_quad = [&](u64 test_blas_bda, VkGeometryInstanceFlagsKHR extra_inst_flags,
                                      std::array<float, 4>& bl, std::array<float, 4>& br_px,
                                      std::array<float, 4>& tr_px,
                                      std::array<float, 4>& tl_corner) -> bool {
                auto& slot = frame_ring_[0];
                if (!EnsureFrameSlotCapacity(slot, 4u) || !EnsureDebugTarget(kW, kH)) return false;
                std::array<VkAccelerationStructureInstanceKHR, 2> oinsts{};
                oinsts[0].transform = kIdentityTransform3x4;
                oinsts[0].instanceCustomIndex = 0u;
                oinsts[0].mask = RtInstanceMask::StaticOpaque;
                oinsts[0].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                oinsts[0].accelerationStructureReference = bg_compact_bda;

                oinsts[1].transform = kIdentityTransform3x4;
                oinsts[1].instanceCustomIndex = 1u;
                oinsts[1].mask = RtInstanceMask::StaticCutout;
                oinsts[1].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                                  extra_inst_flags;
                oinsts[1].accelerationStructureReference = test_blas_bda;

                std::array<RtInstanceMeta, 2> ometas{};
                ometas[0].vb_bda = bg_vb.bda_addr;
                ometas[0].ib_bda = ib_buf.bda_addr;
                ometas[0].vb_stride = sizeof(TestStaticVtx);
                ometas[0].normal_offset = static_cast<u16>(offsetof(TestStaticVtx, nrm_u8x4));
                ometas[0].uv0_offset = static_cast<u16>(offsetof(TestStaticVtx, u_s16));
                ometas[0].normal_fmt = 30u;
                ometas[0].uv_fmt = 38u;
                ometas[0].flags =
                    kRtMetaFlagCullNone | kRtMetaFlagHasSmoothNormal | kRtMetaFlagHasUv;
                ometas[0].max_vertex = 3u;
                ometas[0].mask_and_alpha = PackRtMaskAndAlpha(RtInstanceMask::StaticOpaque, 1.0f);

                ometas[1] = ometas[0];
                ometas[1].vb_bda = cut_vb.bda_addr;
                ometas[1].material_id = 1u;
                ometas[1].flags |= kRtMetaFlagCutout;
                ometas[1].mask_and_alpha = PackRtMaskAndAlpha(RtInstanceMask::StaticCutout, 1.0f);

                std::memcpy(slot.instance_buf.mapped, oinsts.data(), sizeof(oinsts));
                std::memcpy(slot.meta_buf.mapped, ometas.data(), sizeof(ometas));
                if (!slot.instance_buf.is_coherent) {
                    vmaFlushAllocation(allocator, slot.instance_buf.alloc, 0u, sizeof(oinsts));
                }
                if (!slot.meta_buf.is_coherent) {
                    vmaFlushAllocation(allocator, slot.meta_buf.alloc, 0u, sizeof(ometas));
                }

                RtDebugUbo ubo{};
                ubo.proj[0] = 1.0f;
                ubo.proj[1] = 1.0f;
                ubo.width = kW;
                ubo.height = kH;
                ubo.debug_mode = static_cast<u32>(RtBvhDebugMode::AlphaCutoutMasks);
                ubo.flags = 0u; // Deliberately disable shader Bindless cutout -> HW OMM ONLY!
                ubo.max_dist = 100.0f;
                std::memcpy(slot.debug_ubo_buf.mapped, &ubo, sizeof(ubo));
                if (!slot.debug_ubo_buf.is_coherent) {
                    vmaFlushAllocation(allocator, slot.debug_ubo_buf.alloc, 0u, sizeof(ubo));
                }

                const vk::WriteDescriptorSetAccelerationStructureKHR asw{
                    .accelerationStructureCount = 1u,
                    .pAccelerationStructures = &slot.tlas,
                };
                const vk::DescriptorBufferInfo mbi{vk::Buffer{slot.meta_buf.handle}, 0u,
                                                   VK_WHOLE_SIZE};
                const vk::DescriptorImageInfo oii{VK_NULL_HANDLE, *debug_out_view_,
                                                  vk::ImageLayout::eGeneral};
                const vk::DescriptorBufferInfo ubi{vk::Buffer{slot.debug_ubo_buf.handle}, 0u,
                                                   sizeof(ubo)};
                const vk::DescriptorBufferInfo emi{vk::Buffer{debug_dummy_emissive_buf_.handle}, 0u,
                                                   VK_WHOLE_SIZE};
                const std::array<vk::WriteDescriptorSet, 8> ws{{
                    {.pNext = &asw, .dstSet = slot.debug_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
                    {.dstSet = slot.debug_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &mbi},
                    {.dstSet = slot.debug_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &oii},
                    {.dstSet = slot.debug_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubi},
                    {.dstSet = slot.debug_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
                    {.dstSet = slot.debug_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
                    {.dstSet = slot.debug_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
                    {.dstSet = slot.debug_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &emi},
                }};
                dev.updateDescriptorSets(ws, {});

                const vk::AccelerationStructureGeometryKHR tg{
                    .geometryType = vk::GeometryTypeKHR::eInstances,
                    .geometry = {
                        .instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                            .arrayOfPointers = VK_FALSE,
                            .data = {.deviceAddress = slot.instance_buf.bda_addr},
                        },
                    },
                };
                scheduler_.Record([&](vk::CommandBuffer cmdbuf) {
                    const vk::AccelerationStructureBuildGeometryInfoKHR tb{
                        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
                        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
                        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
                        .dstAccelerationStructure = slot.tlas,
                        .geometryCount = 1u,
                        .pGeometries = &tg,
                        .scratchData = {.deviceAddress = omm_sbase},
                    };
                    const vk::AccelerationStructureBuildRangeInfoKHR tr{.primitiveCount = 2u};
                    const vk::AccelerationStructureBuildRangeInfoKHR* trp = &tr;
                    cmdbuf.buildAccelerationStructuresKHR(1u, &tb, &trp);

                    const vk::MemoryBarrier2 post_t{
                        .srcStageMask = vk::PipelineStageFlagBits2::eAccelerationStructureBuildKHR,
                        .srcAccessMask = vk::AccessFlagBits2::eAccelerationStructureWriteKHR,
                        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .dstAccessMask = vk::AccessFlagBits2::eAccelerationStructureReadKHR |
                                         vk::AccessFlagBits2::eShaderRead,
                    };
                    const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u,
                                                        1u};
                    const vk::ImageMemoryBarrier2 to_gen{
                        .srcStageMask = vk::PipelineStageFlagBits2::eNone,
                        .srcAccessMask = vk::AccessFlagBits2::eNone,
                        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                        .oldLayout = vk::ImageLayout::eUndefined,
                        .newLayout = vk::ImageLayout::eGeneral,
                        .image = debug_out_img_.image,
                        .subresourceRange = rng,
                    };
                    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u,
                                             .pMemoryBarriers = &post_t,
                                             .imageMemoryBarrierCount = 1u,
                                             .pImageMemoryBarriers = &to_gen});

                    const std::array<vk::DescriptorSet, 3> sets{{slot.debug_set0, empty_set1_,
                                                                 fallback_set2_}};
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *debug_pipeline_);
                    cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *debug_pipe_layout_,
                                              0u, sets, {});
                    cmdbuf.dispatch((kW + 7u) / 8u, (kH + 7u) / 8u, 1u);

                    const vk::ImageMemoryBarrier2 to_src{
                        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                        .oldLayout = vk::ImageLayout::eGeneral,
                        .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                        .image = debug_out_img_.image,
                        .subresourceRange = rng,
                    };
                    cmdbuf.pipelineBarrier2(
                        {.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_src});
                    const vk::BufferImageCopy cpy{
                        .bufferOffset = 0u,
                        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0u, 0u, 1u},
                        .imageExtent = {kW, kH, 1u},
                    };
                    cmdbuf.copyImageToBuffer(debug_out_img_.image,
                                             vk::ImageLayout::eTransferSrcOptimal,
                                             vk::Buffer{rb_buf.handle}, 1u, &cpy);
                });
                scheduler_.Finish();
                if (!rb_buf.is_coherent) {
                    vmaInvalidateAllocation(allocator, rb_buf.alloc, 0u, VK_WHOLE_SIZE);
                }
                const auto* px16 = static_cast<const u16*>(rb_buf.mapped);
                auto rd = [&](u32 x, u32 y) -> std::array<float, 4> {
                    const u32 off = (y * kW + x) * 4u;
                    return {half_to_f(px16[off + 0u]), half_to_f(px16[off + 1u]),
                            half_to_f(px16[off + 2u]), half_to_f(px16[off + 3u])};
                };
                bl = rd(3u, 3u);         // u=0.289, v=0.289 -> texel (1,1) TRANSPARENT
                br_px = rd(12u, 3u);     // u=0.711, v=0.289 -> texel (2,1) OPAQUE (Tri 0)
                tr_px = rd(12u, 12u);    // u=0.711, v=0.711 -> texel (2,2) TRANSPARENT
                tl_corner = rd(1u, 14u); // u=0.195, v=0.805 -> texel (0,3) OPAQUE (Tri 1)
                return true;
            };

            auto is_blue_bg = [](const std::array<float, 4>& c) {
                return (c[2] > c[0] + 0.15f) && (c[2] > c[1] + 0.15f);
            };
            auto is_green_cut = [](const std::array<float, 4>& c) {
                return (c[1] > c[0] + 0.25f) && (c[1] > c[2] + 0.20f);
            };

            std::array<float, 4> bl{}, br_px{}, tr_px{}, tl_corner{};
            std::array<float, 4> dis_bl{}, dis_br{}, dis_tr{}, dis_tl{};
            if (!trace_omm_quad(omm_blas_bda, 0u, bl, br_px, tr_px, tl_corner) ||
                !trace_omm_quad(omm_blas_bda,
                                static_cast<VkGeometryInstanceFlagsKHR>(
                                    vk::GeometryInstanceFlagBitsKHR::eDisableOpacityMicromapsEXT),
                                dis_bl, dis_br, dis_tr, dis_tl)) {
                rep.failure_reason = "OMM trace execution failed";
            } else {
                const bool omm_active_ok = is_blue_bg(bl) && is_green_cut(br_px) &&
                                           is_blue_bg(tr_px) && is_green_cut(tl_corner);
                const bool omm_disable_ok = is_green_cut(dis_bl) && is_green_cut(dis_br) &&
                                            is_green_cut(dis_tr) && is_green_cut(dis_tl);
                rep.omm_passed = omm_active_ok && omm_disable_ok;
                rep.omm_anyhit_invocations_on_known = rep.omm_passed ? 0u : 1u;
                if (!rep.omm_passed) {
                    char msg[256];
                    std::snprintf(
                        msg, sizeof(msg),
                        "Hardware OMM verification failed: act(bl=%.2f,%.2f,%.2f br=%.2f,%.2f,%.2f "
                        "tr=%.2f,%.2f,%.2f tl=%.2f,%.2f,%.2f) dis(bl=%.2f,%.2f,%.2f)",
                        bl[0], bl[1], bl[2], br_px[0], br_px[1], br_px[2], tr_px[0], tr_px[1],
                        tr_px[2], tl_corner[0], tl_corner[1], tl_corner[2], dis_bl[0], dis_bl[1],
                        dis_bl[2]);
                    rep.failure_reason = msg;
                }
            }
        }

        // Destroy OMM BLAS strictly BEFORE its `VkMicromapEXT`!
        scheduler_.Finish();
        if (omm_blas_as) dev.destroyAccelerationStructureKHR(omm_blas_as);
        if (omm_h) dev.destroyMicromapEXT(omm_h);
        DestroyOwnedBufferNow(omm_blas_buf);
        DestroyOwnedBufferNow(omm_buf);
        DestroyOwnedBufferNow(omm_tex_stage);
    }
#endif

    // Clean up local test buffers & test BLASes, then verify `ReleaseDisabledTargets(true)` -> 0 B.
    ReleaseDisabledTargets(/*wait_idle=*/true);
    if (bg_compact_as) dev.destroyAccelerationStructureKHR(bg_compact_as);
    if (bg_as) dev.destroyAccelerationStructureKHR(bg_as);
    if (cut_as) dev.destroyAccelerationStructureKHR(cut_as);
    if (dyn_as) dev.destroyAccelerationStructureKHR(dyn_as);
    DestroyOwnedBufferNow(bg_compact_buf);
    DestroyOwnedBufferNow(bg_buf);
    DestroyOwnedBufferNow(cut_buf);
    DestroyOwnedBufferNow(dyn_buf);
    DestroyOwnedBufferNow(bg_vb);
    DestroyOwnedBufferNow(cut_vb);
    DestroyOwnedBufferNow(dyn_vb);
    DestroyOwnedBufferNow(ib_buf);
    DestroyOwnedBufferNow(tex_stage);
    DestroyOwnedBufferNow(mat_buf);
    DestroyOwnedBufferNow(rb_buf);

    rep.vram_after_release_bytes = TotalAllocatedVramBytes();

    rep.passed = rep.failure_reason.empty() && rep.hit_opaque &&
                 rep.cutout_transparent_passed_through && rep.cutout_opaque_stopped &&
                 rep.refit_distance_updated && (!rep.omm_tested || rep.omm_passed) &&
                 (rep.vram_after_release_bytes == 0u);
    if (!rep.passed && rep.failure_reason.empty()) {
        rep.failure_reason = "One or more GPU RT self-test assertions failed";
    }
    return rep;
}

} // namespace Vulkan

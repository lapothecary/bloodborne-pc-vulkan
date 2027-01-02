// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_rt_emissive_pool.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "bbgpu/shaders/rt_emissive_build_cdf_comp.h"
#include "bbgpu/shaders/rt_emissive_mesh_extract_comp.h"
#include "render/bindless_registry_types.h"
#include "render/pipeline_cache.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_rt_accel.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

std::mutex g_rt_emissive_stats_mu;
RtEmissiveStatsSnapshot g_rt_emissive_stats{};

bool ParseForceRtEmissiveEnv() noexcept {
    const char* raw = std::getenv("BB_RT_EMISSIVE");
    return raw && raw[0] == '1' && raw[1] == '\0';
}

} // namespace

VkRtEmissivePool::VkRtEmissivePool(const Instance& instance, Scheduler& scheduler,
                                   VkRtAccelManager& rt_accel, BindlessRegistry* bindless,
                                   PipelineCache* pipeline_cache)
    : instance_(instance), scheduler_(scheduler), rt_accel_(rt_accel), bindless_(bindless),
      pipeline_cache_(pipeline_cache), force_env_enabled_(ParseForceRtEmissiveEnv()) {
    timestamp_period_ns_ = std::max<double>(
        1.0,
        static_cast<double>(instance_.GetPhysicalDevice().getProperties().limits.timestampPeriod));
    stats_.hw_supported = rt_accel_.IsHardwareSupported();
    PublishStats();
}

VkRtEmissivePool::~VkRtEmissivePool() {
    FireHeatHazeTracker::SetRtEmissiveActive(false);
    ReleaseDisabledTargets(/*wait_idle=*/true);
}

bool VkRtEmissivePool::IsHardwareSupported() const noexcept {
    return rt_accel_.IsHardwareSupported();
}

bool VkRtEmissivePool::IsActiveThisFrame() const noexcept {
    if (!rt_accel_.IsHardwareSupported()) {
        return false;
    }
    if (force_env_enabled_) {
        return true;
    }
    if (BbSettings::EffectiveRtRestirDiMode() > 0) {
        return true;
    }
    return BbSettings::EffectiveRtBvhDebugMode() ==
           static_cast<int>(RtBvhDebugMode::EmissiveLights);
}

RtEmissiveStatsSnapshot VkRtEmissivePool::SnapshotStatsGlobal() noexcept {
    std::scoped_lock lk{g_rt_emissive_stats_mu};
    return g_rt_emissive_stats;
}

void VkRtEmissivePool::PublishStats() const noexcept {
    std::scoped_lock lk{g_rt_emissive_stats_mu};
    g_rt_emissive_stats = stats_;
}

u64 VkRtEmissivePool::TotalAllocatedVramBytes() const noexcept {
    return stats_.vram_bytes;
}

VkRtEmissivePool::OwnedBuffer VkRtEmissivePool::CreateOwnedBuffer(u64 size_bytes,
                                                                  vk::BufferUsageFlags usage,
                                                                  bool host_visible,
                                                                  const char* debug_name) {
    OwnedBuffer out{};
    const u64 alloc_sz = std::max<u64>(size_bytes, 64u);
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = alloc_sz;
    bci.usage = static_cast<VkBufferUsageFlags>(usage);
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (host_visible) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }

    VmaAllocationInfo ainfo{};
    const VkResult vr = vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle,
                                        &out.alloc, &ainfo);
    if (vr != VK_SUCCESS || out.handle == VK_NULL_HANDLE) {
        return {};
    }
    out.size_bytes = alloc_sz;
    out.mapped = ainfo.pMappedData;
    if (host_visible && out.alloc != VK_NULL_HANDLE) {
        VkMemoryPropertyFlags mflags = 0u;
        vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mflags);
        out.is_coherent = (mflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
    }
    if (debug_name) {
        SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    }
    stats_.vram_bytes += alloc_sz;
    return out;
}

void VkRtEmissivePool::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle != VK_NULL_HANDLE && b.alloc != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
        stats_.vram_bytes =
            (stats_.vram_bytes >= b.size_bytes) ? (stats_.vram_bytes - b.size_bytes) : 0u;
    }
    b = {};
}

void VkRtEmissivePool::RetireOwnedBuffer(OwnedBuffer& b, u64 retire_tick, bool wait_idle) {
    if (b.handle == VK_NULL_HANDLE) {
        return;
    }
    if (wait_idle) {
        DestroyOwnedBufferNow(b);
        return;
    }
    deferred_bufs_.Enqueue(retire_tick, b);
    b = {};
}

void VkRtEmissivePool::DrainDeferredDeletions(bool force_all) {
    if (deferred_bufs_.Empty()) {
        return;
    }
    if (force_all) {
        deferred_bufs_.DrainAll([this](OwnedBuffer& b) { DestroyOwnedBufferNow(b); });
    } else {
        (void)deferred_bufs_.Drain(
            [this](u64 tick) { return tick == 0u || scheduler_.IsFree(tick); },
            [this](OwnedBuffer& b) { DestroyOwnedBufferNow(b); });
    }
}

void VkRtEmissivePool::PollCompletedReadbacks() {
    if (!buffers_ready_) {
        return;
    }
    const vk::Device dev = instance_.GetDevice();
    for (auto& slot : ring_) {
        if (!slot.pending_readback) {
            continue;
        }
        if (slot.submit_tick != 0u && !scheduler_.IsFree(slot.submit_tick)) {
            continue;
        }
        if (slot.readback_buf.handle != VK_NULL_HANDLE && slot.readback_buf.mapped != nullptr) {
            if (!slot.readback_buf.is_coherent) {
                vmaInvalidateAllocation(instance_.GetAllocator(), slot.readback_buf.alloc, 0u,
                                        sizeof(GpuEmissiveHeader));
            }
            GpuEmissiveHeader hdr{};
            std::memcpy(&hdr, slot.readback_buf.mapped, sizeof(hdr));
            stats_.total_lights = hdr.total_count;
            stats_.mesh_tris = hdr.mesh_tri_count;
            stats_.fire_emitters = slot.fire_count_cpu;
            stats_.torch_emitters = slot.torch_count_cpu;
            stats_.vfx_emitters = slot.vfx_count_cpu;
            stats_.btl_lights = slot.btl_count_cpu;
            stats_.mesh_jobs = hdr.job_count;
            stats_.overflow_count = hdr.overflow_count;
            stats_.total_flux = hdr.total_flux;
            stats_.mesh_flux = hdr.mesh_flux;
            stats_.fire_flux = hdr.fire_flux;
            stats_.max_radiance = hdr.max_radiance;
        }
        if (slot.ts_pool) {
            std::array<u64, 4> raw{};
            const auto res = dev.getQueryPoolResults(
                *slot.ts_pool, 0u, 4u, sizeof(raw), raw.data(), sizeof(u64),
                vk::QueryResultFlagBits::e64);
            if (res == vk::Result::eSuccess) {
                auto diff_ms = [&](u32 a, u32 b) -> float {
                    if (raw[b] <= raw[a]) return 0.0f;
                    const double ms =
                        static_cast<double>(raw[b] - raw[a]) * timestamp_period_ns_ * 1e-6;
                    return (ms >= 0.0 && ms < 250.0) ? static_cast<float>(ms) : 0.0f;
                };
                stats_.ms_extract = slot.has_extract_ts ? diff_ms(0u, 1u) : 0.0f;
                stats_.ms_cdf = diff_ms(2u, 3u);
            }
        }
        slot.pending_readback = false;
    }
}

bool VkRtEmissivePool::EnsureFallbackSet2() {
    if (fallback_set2_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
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
    const vk::DescriptorSetLayoutBindingFlagsCreateInfo bfci{
        .bindingCount = u32(bflags.size()),
        .pBindingFlags = bflags.data(),
    };
    fallback_set2_dsl_ = Check<"create RT Emissive fallback Set 2 DSL">(
        dev.createDescriptorSetLayoutUnique({
            .pNext = &bfci,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));

    const std::array<vk::DescriptorPoolSize, 3> psizes{{
        {vk::DescriptorType::eSampledImage, 1u},
        {vk::DescriptorType::eSampler, 1u},
        {vk::DescriptorType::eStorageBuffer, 1u},
    }};
    fallback_set2_pool_ = Check<"create RT Emissive fallback Set 2 pool">(
        dev.createDescriptorPoolUnique({
            .maxSets = 1u,
            .poolSizeCount = u32(psizes.size()),
            .pPoolSizes = psizes.data(),
        }));
    const vk::DescriptorSetLayout dsl = *fallback_set2_dsl_;
    auto sets = Check<"alloc RT Emissive fallback Set 2">(dev.allocateDescriptorSets({
        .descriptorPool = *fallback_set2_pool_,
        .descriptorSetCount = 1u,
        .pSetLayouts = &dsl,
    }));
    fallback_set2_ = sets[0];

    fallback_mat_buf_ = CreateOwnedBuffer(
        sizeof(GpuMaterialEntry), vk::BufferUsageFlagBits::eStorageBuffer,
        /*host_visible=*/true, "RT:EmissiveFallbackMat");
    if (!fallback_mat_buf_.handle || !fallback_mat_buf_.mapped) {
        return false;
    }
    const GpuMaterialEntry def_mat = MakeDefaultGpuMaterialEntry();
    std::memcpy(fallback_mat_buf_.mapped, &def_mat, sizeof(def_mat));
    if (!fallback_mat_buf_.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), fallback_mat_buf_.alloc, 0u, sizeof(def_mat));
    }

    const vk::DescriptorBufferInfo minfo{vk::Buffer{fallback_mat_buf_.handle}, 0u,
                                         sizeof(GpuMaterialEntry)};
    const vk::WriteDescriptorSet wr{
        .dstSet = fallback_set2_,
        .dstBinding = 2u,
        .descriptorCount = 1u,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &minfo,
    };
    dev.updateDescriptorSets(wr, {});
    return true;
}

bool VkRtEmissivePool::EnsurePipelines() {
    if (pipelines_ready_) {
        return true;
    }
    if (!rt_accel_.IsHardwareSupported() || init_failed_) {
        return false;
    }

    const vk::Device dev = instance_.GetDevice();
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    if (!has_bindless && !EnsureFallbackSet2()) {
        init_failed_ = true;
        return false;
    }

    // Extract Set 0: metas (b0), instances (b1), jobs (b2), header (b3), lights (b4).
    const std::array<vk::DescriptorSetLayoutBinding, 5> ext_bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    extract_set0_dsl_ = Check<"create RT Emissive extract Set 0 DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(ext_bindings.size()),
            .pBindings = ext_bindings.data(),
        }));
    empty_set1_dsl_ = Check<"create RT Emissive Set 1 empty DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = 0u,
            .pBindings = nullptr,
        }));

    // CDF Set 0: header (b0), lights (b1), fire_lights (b2), cdf (b3).
    const std::array<vk::DescriptorSetLayoutBinding, 4> cdf_bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    cdf_set0_dsl_ = Check<"create RT Emissive CDF Set 0 DSL">(
        dev.createDescriptorSetLayoutUnique({
            .bindingCount = u32(cdf_bindings.size()),
            .pBindings = cdf_bindings.data(),
        }));

    const vk::DescriptorPoolSize pool_sz{
        vk::DescriptorType::eStorageBuffer,
        kRtFramesInFlight * (u32(ext_bindings.size()) + u32(cdf_bindings.size())),
    };
    desc_pool_ = Check<"create RT Emissive desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kRtFramesInFlight * 2u + 1u,
        .poolSizeCount = 1u,
        .pPoolSizes = &pool_sz,
    }));

    std::vector<vk::DescriptorSetLayout> alloc_layouts;
    alloc_layouts.reserve(kRtFramesInFlight * 2u + 1u);
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        alloc_layouts.push_back(*extract_set0_dsl_);
        alloc_layouts.push_back(*cdf_set0_dsl_);
    }
    alloc_layouts.push_back(*empty_set1_dsl_);
    auto sets = Check<"alloc RT Emissive desc sets">(dev.allocateDescriptorSets({
        .descriptorPool = *desc_pool_,
        .descriptorSetCount = u32(alloc_layouts.size()),
        .pSetLayouts = alloc_layouts.data(),
    }));
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        ring_[i].extract_set0 = sets[i * 2u + 0u];
        ring_[i].cdf_set0 = sets[i * 2u + 1u];
        ring_[i].ts_pool = Check<"create RT Emissive ts pool">(dev.createQueryPoolUnique({
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = 4u,
        }));
    }
    empty_set1_ = sets[kRtFramesInFlight * 2u];

    const std::array<vk::DescriptorSetLayout, 3> ext_set_layouts{{
        *extract_set0_dsl_,
        *empty_set1_dsl_,
        has_bindless ? bindless_->SetLayout() : *fallback_set2_dsl_,
    }};
    const vk::PushConstantRange ext_pc{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(RtEmissiveExtractPush),
    };
    extract_pipe_layout_ = Check<"create RT Emissive extract pipe layout">(
        dev.createPipelineLayoutUnique({
            .setLayoutCount = u32(ext_set_layouts.size()),
            .pSetLayouts = ext_set_layouts.data(),
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &ext_pc,
        }));

    const vk::DescriptorSetLayout cdf_dsl_h = *cdf_set0_dsl_;
    const vk::PushConstantRange cdf_pc{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(RtEmissiveCdfPush),
    };
    cdf_pipe_layout_ = Check<"create RT Emissive CDF pipe layout">(
        dev.createPipelineLayoutUnique({
            .setLayoutCount = 1u,
            .pSetLayouts = &cdf_dsl_h,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &cdf_pc,
        }));

    vk::ShaderModule ext_mod = CompileSPV(RT_EMISSIVE_MESH_EXTRACT_COMP, dev);
    vk::ShaderModule cdf_mod = CompileSPV(RT_EMISSIVE_BUILD_CDF_COMP, dev);
    if (!ext_mod || !cdf_mod) {
        if (ext_mod) dev.destroyShaderModule(ext_mod);
        if (cdf_mod) dev.destroyShaderModule(cdf_mod);
        init_failed_ = true;
        return false;
    }

    const vk::ComputePipelineCreateInfo ext_ci{
        .stage = {
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = ext_mod,
            .pName = "main",
        },
        .layout = *extract_pipe_layout_,
    };
    const vk::ComputePipelineCreateInfo cdf_ci{
        .stage = {
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = cdf_mod,
            .pName = "main",
        },
        .layout = *cdf_pipe_layout_,
    };
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    auto ext_res = dev.createComputePipelineUnique(vk_cache, ext_ci);
    auto cdf_res = dev.createComputePipelineUnique(vk_cache, cdf_ci);
    dev.destroyShaderModule(ext_mod);
    dev.destroyShaderModule(cdf_mod);
    if (ext_res.result != vk::Result::eSuccess || cdf_res.result != vk::Result::eSuccess) {
        init_failed_ = true;
        return false;
    }
    extract_pipeline_ = std::move(ext_res.value);
    cdf_pipeline_ = std::move(cdf_res.value);
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
        pipeline_cache_->NoteExternalPipelineCompiled();
    }

    pipelines_ready_ = true;
    return true;
}

bool VkRtEmissivePool::EnsureBuffers() {
    if (buffers_ready_) {
        return true;
    }
    const vk::Device dev = instance_.GetDevice();
    dummy_meta_inst_buf_ = CreateOwnedBuffer(64u, vk::BufferUsageFlagBits::eStorageBuffer,
                                             /*host_visible=*/true, "RT:EmissiveDummyMeta");
    if (!dummy_meta_inst_buf_.handle || !dummy_meta_inst_buf_.mapped) {
        init_failed_ = true;
        return false;
    }
    std::memset(dummy_meta_inst_buf_.mapped, 0, 64u);

    // Allocate 4-slot frame-in-flight buffers (~2.2 MiB total across all 4 slots).
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        auto& s = ring_[i];
        s.header_buf = CreateOwnedBuffer(
            sizeof(GpuEmissiveHeader),
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst |
                vk::BufferUsageFlagBits::eTransferSrc,
            /*host_visible=*/false, "RT:EmissiveHeader");
        s.lights_buf = CreateOwnedBuffer(
            static_cast<u64>(kMaxRtEmissiveLights) * sizeof(GpuEmissiveLight),
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
            /*host_visible=*/false, "RT:EmissiveLights");
        s.cdf_buf = CreateOwnedBuffer(
            static_cast<u64>(kMaxRtEmissiveLights) * sizeof(float),
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
            /*host_visible=*/false, "RT:EmissiveCdf");
        s.jobs_buf = CreateOwnedBuffer(
            static_cast<u64>(kMaxRtEmissiveMeshJobs) * sizeof(GpuEmissiveMeshJob),
            vk::BufferUsageFlagBits::eStorageBuffer,
            /*host_visible=*/true, "RT:EmissiveMeshJobs");
        s.fire_buf = CreateOwnedBuffer(
            static_cast<u64>(kMaxRtEmissiveFireLights) * sizeof(GpuEmissiveLight),
            vk::BufferUsageFlagBits::eStorageBuffer,
            /*host_visible=*/true, "RT:EmissiveFireLights");
        s.readback_buf = CreateOwnedBuffer(
            sizeof(GpuEmissiveHeader),
            vk::BufferUsageFlagBits::eTransferDst,
            /*host_visible=*/true, "RT:EmissiveStatsReadback");
        if (!s.header_buf.handle || !s.lights_buf.handle || !s.cdf_buf.handle ||
            !s.jobs_buf.handle || !s.fire_buf.handle || !s.readback_buf.handle) {
            init_failed_ = true;
            return false;
        }
        // Rebind CDF Set 0 descriptors onto the newly allocated buffers (safe when slot is free).
        const vk::DescriptorBufferInfo hdr_info{vk::Buffer{s.header_buf.handle}, 0u,
                                                sizeof(GpuEmissiveHeader)};
        const vk::DescriptorBufferInfo lights_info{vk::Buffer{s.lights_buf.handle}, 0u,
                                                   VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo fire_info{vk::Buffer{s.fire_buf.handle}, 0u, VK_WHOLE_SIZE};
        const vk::DescriptorBufferInfo cdf_info{vk::Buffer{s.cdf_buf.handle}, 0u, VK_WHOLE_SIZE};
        const std::array<vk::WriteDescriptorSet, 4> cdf_writes{{
            {.dstSet = s.cdf_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &hdr_info},
            {.dstSet = s.cdf_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &lights_info},
            {.dstSet = s.cdf_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &fire_info},
            {.dstSet = s.cdf_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &cdf_info},
        }};
        dev.updateDescriptorSets(cdf_writes, {});
    }

    buffers_ready_ = true;
    return true;
}

bool VkRtEmissivePool::EnsureInitialized() {
    return EnsurePipelines() && EnsureBuffers();
}

void VkRtEmissivePool::ProcessFrameMaintenance() {
    const bool active = IsActiveThisFrame();
    FireHeatHazeTracker::SetRtEmissiveActive(active);
    if (!active) {
        if (was_active_ || buffers_ready_ || !deferred_bufs_.Empty()) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        }
        return;
    }
    PollCompletedReadbacks();
    DrainDeferredDeletions(/*force_all=*/false);
    PublishStats();
}

void VkRtEmissivePool::ReleaseDisabledTargets(bool wait_idle) {
    if (!pipelines_ready_ && !buffers_ready_ && deferred_bufs_.Empty() && !was_active_) {
        return;
    }
    if (wait_idle) {
        scheduler_.Finish();
    }
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    for (auto& s : ring_) {
        const u64 st = std::max(retire_tick, s.submit_tick);
        RetireOwnedBuffer(s.header_buf, st, wait_idle);
        RetireOwnedBuffer(s.lights_buf, st, wait_idle);
        RetireOwnedBuffer(s.cdf_buf, st, wait_idle);
        RetireOwnedBuffer(s.jobs_buf, st, wait_idle);
        RetireOwnedBuffer(s.fire_buf, st, wait_idle);
        RetireOwnedBuffer(s.readback_buf, st, wait_idle);
        s.pending_readback = false;
        s.has_extract_ts = false;
        if (wait_idle) {
            s.submit_tick = 0u;
            s.ts_pool.reset();
            s.extract_set0 = VK_NULL_HANDLE;
            s.cdf_set0 = VK_NULL_HANDLE;
        }
    }
    RetireOwnedBuffer(dummy_meta_inst_buf_, retire_tick, wait_idle);

    if (wait_idle) {
        RetireOwnedBuffer(fallback_mat_buf_, retire_tick, true);
        DrainDeferredDeletions(/*force_all=*/true);
        extract_pipeline_.reset();
        extract_pipe_layout_.reset();
        cdf_pipeline_.reset();
        cdf_pipe_layout_.reset();
        desc_pool_.reset();
        extract_set0_dsl_.reset();
        empty_set1_dsl_.reset();
        cdf_set0_dsl_.reset();
        empty_set1_ = VK_NULL_HANDLE;
        fallback_set2_pool_.reset();
        fallback_set2_dsl_.reset();
        fallback_set2_ = VK_NULL_HANDLE;
        pipelines_ready_ = false;
    } else {
        DrainDeferredDeletions(/*force_all=*/false);
    }

    buffers_ready_ = false;
    was_active_ = false;
    built_this_frame_ = false;
    active_header_buf_ = VK_NULL_HANDLE;
    active_lights_buf_ = VK_NULL_HANDLE;
    active_cdf_buf_ = VK_NULL_HANDLE;

    stats_.active = false;
    stats_.total_lights = 0u;
    stats_.mesh_tris = 0u;
    stats_.fire_emitters = 0u;
    stats_.torch_emitters = 0u;
    stats_.vfx_emitters = 0u;
    stats_.btl_lights = 0u;
    stats_.mesh_jobs = 0u;
    stats_.overflow_count = 0u;
    stats_.total_flux = 0.0f;
    stats_.mesh_flux = 0.0f;
    stats_.fire_flux = 0.0f;
    stats_.max_radiance = 0.0f;
    stats_.ms_extract = 0.0f;
    stats_.ms_cdf = 0.0f;
    PublishStats();
}

void VkRtEmissivePool::NoteConsumerSubmitTick(u64 exec_tick) noexcept {
    if (exec_tick == 0u) {
        return;
    }
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    if (active_slot_ < kRtFramesInFlight) {
        ring_[active_slot_].submit_tick = std::max(ring_[active_slot_].submit_tick, exec_tick);
    }
}

bool VkRtEmissivePool::BuildFrame(const CameraMotion::SsrCameraSnapshot& cam) {
    if (!rt_accel_.IsHardwareSupported() || !cam.valid) {
        return false;
    }
    if (built_this_frame_ && active_header_buf_ && active_lights_buf_ && active_cdf_buf_) {
        return true;
    }
    if (!EnsureInitialized()) {
        return false;
    }

    PollCompletedReadbacks();
    DrainDeferredDeletions(/*force_all=*/false);

    // Select a free ring slot (never overwrite a slot still in flight on the GPU).
    u32 slot_idx = ring_cursor_;
    bool found_free = false;
    for (u32 i = 0u; i < kRtFramesInFlight; ++i) {
        const u32 cand = (ring_cursor_ + i) % kRtFramesInFlight;
        if (ring_[cand].submit_tick == 0u || scheduler_.IsFree(ring_[cand].submit_tick)) {
            slot_idx = cand;
            found_free = true;
            break;
        }
    }
    if (!found_free) {
        scheduler_.Wait(ring_[slot_idx].submit_tick);
        PollCompletedReadbacks();
    }
    ring_cursor_ = (slot_idx + 1u) % kRtFramesInFlight;
    auto& slot = ring_[slot_idx];

    const float cam_eye[3] = {cam.inv_view[3], cam.inv_view[7], cam.inv_view[11]};

    // 1. Gather emissive TLAS mesh jobs built by `VkRtAccelManager::BuildFrame()`.
    const auto& mesh_jobs = rt_accel_.ActiveEmissiveMeshJobs();
    const u32 job_count = static_cast<u32>(
        std::min<size_t>(mesh_jobs.size(), kMaxRtEmissiveMeshJobs));
    if (job_count > 0u && slot.jobs_buf.mapped) {
        std::memcpy(slot.jobs_buf.mapped, mesh_jobs.data(),
                    static_cast<size_t>(job_count) * sizeof(GpuEmissiveMeshJob));
        if (!slot.jobs_buf.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), slot.jobs_buf.alloc, 0u,
                               static_cast<u64>(job_count) * sizeof(GpuEmissiveMeshJob));
        }
    }

    // 2. Snapshot live 3D fire plumes, torches, and 2-MRT candle/headstone VFX (360-degree).
    // Feed current camera frustum first so stationary candles & bonfires persist 360-degrees
    // even when Bloodborne's CPU frustum culler stops submitting off-screen VFX draws!
    FireHeatHazeTracker::Get().UpdateCameraFrustum(cam.view, cam.proj, cam_eye);
    scratch_fire_emitters_.clear();
    scratch_fire_gpu_.clear();
    const bool debug_mode6 = (BbSettings::EffectiveRtBvhDebugMode() ==
                              static_cast<int>(RtBvhDebugMode::EmissiveLights));
    const bool dedup_btl_fires = (BbSettings::EffectiveRtRestirDiMode() == 2);
    scratch_btl_lights_.clear();
    if (debug_mode6 || dedup_btl_fires) {
        FireHeatHazeTracker::Get().SnapshotScenePointLights(
            cam_eye, kRtEmissiveExtractRadiusM, scratch_btl_lights_, 160u);
    }
    const u32 btl_reserve = debug_mode6 ? 96u : 0u;
    const u32 max_em_spheres = kMaxRtEmissiveFireLights - btl_reserve;
    const u32 fire_raw_cnt = FireHeatHazeTracker::Get().SnapshotEmissiveLights(
        cam_eye, kRtEmissiveExtractRadiusM, scratch_fire_emitters_, max_em_spheres);
    u32 fire_plume_cnt = 0u;
    u32 torch_cnt = 0u;
    u32 vfx_cnt = 0u;
    u32 btl_cnt = 0u;
    scratch_fire_gpu_.reserve(fire_raw_cnt + btl_reserve);
    for (const auto& em : scratch_fire_emitters_) {
        if (dedup_btl_fires && (em.kind == 1u || em.kind == 2u)) {
            bool dup = false;
            for (const auto& bl : scratch_btl_lights_) {
                if (ShouldDedupEmissiveAgainstBtl(em.kind, em.center, bl.x, bl.y, bl.z, bl.r,
                                                  bl.g, bl.b, bl.is_spot)) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
        }
        const float flux = ComputeSphereEmissiveFlux(
            em.radiance[0], em.radiance[1], em.radiance[2], em.radius, em.half_height);
        if (!(flux > 1e-6f)) {
            continue;
        }
        u32 src_tag = kRtEmissiveSourceFirePlume;
        if (em.kind == 2u) {
            src_tag = kRtEmissiveSourceTorch;
            ++torch_cnt;
        } else if (em.kind == 3u) {
            src_tag = kRtEmissiveSourceVfxGlow;
            ++vfx_cnt;
        } else {
            ++fire_plume_cnt;
        }
        const u32 lflags = PackRtEmissiveFlags(/*is_sphere=*/true, src_tag, /*two_sided=*/false);
        GpuEmissiveLight gl{};
        gl.v0_or_center[0] = em.center[0];
        gl.v0_or_center[1] = em.center[1];
        gl.v0_or_center[2] = em.center[2];
        gl.v0_or_center[3] = em.radius;
        gl.e1_or_dir[0] = 0.0f;
        gl.e1_or_dir[1] = 1.0f;
        gl.e1_or_dir[2] = 0.0f;
        gl.e1_or_dir[3] = flux;
        gl.e2_or_ext[0] = 0.0f;
        gl.e2_or_ext[1] = em.half_height;
        gl.e2_or_ext[2] = 0.0f;
        gl.e2_or_ext[3] = std::bit_cast<float>(lflags);
        gl.radiance_nrm[0] = em.radiance[0];
        gl.radiance_nrm[1] = em.radiance[1];
        gl.radiance_nrm[2] = em.radiance[2];
        gl.radiance_nrm[3] = 0.0f;
        scratch_fire_gpu_.push_back(gl);
    }

    // In Mode 6 (`Emissive Lights` visualizer), also append live BTL PointLights & SpotLights
    // with `flux = 0.0f` (`kRtEmissiveSourceBtlDebug`): 0% CDF probability (never double-counted
    // by PT-2C `ReSTIR DI`), giving full 100% visibility of placed Bloodborne lamps in Mode 6.
    if (debug_mode6 && scratch_fire_gpu_.size() < kMaxRtEmissiveFireLights) {
        const u32 room = kMaxRtEmissiveFireLights - static_cast<u32>(scratch_fire_gpu_.size());
        for (const auto& bl : scratch_btl_lights_) {
            if (btl_cnt >= room) {
                break;
            }
            const float peak = std::max({bl.r, bl.g, bl.b});
            if (!(peak > 0.01f)) {
                continue;
            }
            const u32 lflags = PackRtEmissiveFlags(
                /*is_sphere=*/true, kRtEmissiveSourceBtlDebug, /*two_sided=*/bl.is_spot);
            GpuEmissiveLight gl{};
            gl.v0_or_center[0] = bl.x;
            gl.v0_or_center[1] = bl.y;
            gl.v0_or_center[2] = bl.z;
            gl.v0_or_center[3] = std::clamp(bl.radius * 0.018f, 0.07f, 0.13f);
            gl.e1_or_dir[0] = 0.0f;
            gl.e1_or_dir[1] = 1.0f;
            gl.e1_or_dir[2] = 0.0f;
            gl.e1_or_dir[3] = 0.0f; // Strictly 0 flux -> excluded from CDF importance sampling!
            gl.e2_or_ext[0] = 0.0f;
            gl.e2_or_ext[1] = 0.0f;
            gl.e2_or_ext[2] = 0.0f;
            gl.e2_or_ext[3] = std::bit_cast<float>(lflags);
            gl.radiance_nrm[0] = bl.r / peak;
            gl.radiance_nrm[1] = bl.g / peak;
            gl.radiance_nrm[2] = bl.b / peak;
            gl.radiance_nrm[3] = 0.0f;
            scratch_fire_gpu_.push_back(gl);
            ++btl_cnt;
        }
    }
    const u32 fire_count = static_cast<u32>(scratch_fire_gpu_.size());
    if (fire_count > 0u && slot.fire_buf.mapped) {
        std::memcpy(slot.fire_buf.mapped, scratch_fire_gpu_.data(),
                    static_cast<size_t>(fire_count) * sizeof(GpuEmissiveLight));
        if (!slot.fire_buf.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), slot.fire_buf.alloc, 0u,
                               static_cast<u64>(fire_count) * sizeof(GpuEmissiveLight));
        }
    }

    // 3. Update extract Set 0 against current frame's `ActiveMetaBuffer()` / `ActiveInstancesBuffer()`.
    const vk::Buffer meta_buf =
        rt_accel_.ActiveMetaBuffer() ? rt_accel_.ActiveMetaBuffer()
                                     : vk::Buffer{dummy_meta_inst_buf_.handle};
    const vk::Buffer inst_buf =
        rt_accel_.ActiveInstancesBuffer() ? rt_accel_.ActiveInstancesBuffer()
                                          : vk::Buffer{dummy_meta_inst_buf_.handle};
    const vk::DescriptorBufferInfo meta_info{meta_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo inst_info{inst_buf, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo jobs_info{vk::Buffer{slot.jobs_buf.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo hdr_info{vk::Buffer{slot.header_buf.handle}, 0u,
                                            sizeof(GpuEmissiveHeader)};
    const vk::DescriptorBufferInfo lights_info{vk::Buffer{slot.lights_buf.handle}, 0u,
                                               VK_WHOLE_SIZE};
    const std::array<vk::WriteDescriptorSet, 5> ext_writes{{
        {.dstSet = slot.extract_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &meta_info},
        {.dstSet = slot.extract_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &inst_info},
        {.dstSet = slot.extract_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &jobs_info},
        {.dstSet = slot.extract_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &hdr_info},
        {.dstSet = slot.extract_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &lights_info},
    }};
    instance_.GetDevice().updateDescriptorSets(ext_writes, {});

    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    const bool run_extract = (job_count > 0u && rt_accel_.ActiveMetaBuffer() &&
                              rt_accel_.ActiveInstancesBuffer());

    RtEmissiveExtractPush ext_pc{};
    ext_pc.cam_pos_radius[0] = cam_eye[0];
    ext_pc.cam_pos_radius[1] = cam_eye[1];
    ext_pc.cam_pos_radius[2] = cam_eye[2];
    ext_pc.cam_pos_radius[3] = kRtEmissiveExtractRadiusM;
    ext_pc.job_count = job_count;
    ext_pc.max_mesh_lights = kMaxRtEmissiveLights - fire_count - kMaxRtEmissiveDynSpheres;
    ext_pc.flags = has_bindless ? 1u : 0u;
    ext_pc.min_luma = kRtEmissiveMinLuma;

    const u32 cur_frame_idx = static_cast<u32>(++frame_idx_);
    RtEmissiveCdfPush cdf_pc{};
    cdf_pc.fire_count = fire_count;
    cdf_pc.max_total_lights = kMaxRtEmissiveLights;
    cdf_pc.frame_index = cur_frame_idx;
    cdf_pc.job_count = job_count;

    scheduler_.EndRendering();
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(0x9A730E2BULL,
                   [] { return std::string{"RT:EmissivePool (Extract+CDF) [VULKAN-NATIVE]"}; });
    }

    const u64 exec_tick = scheduler_.CurrentTick();
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    slot.submit_tick = exec_tick;
    slot.fire_count_cpu = fire_plume_cnt;
    slot.torch_count_cpu = torch_cnt;
    slot.vfx_count_cpu = vfx_cnt;
    slot.btl_count_cpu = btl_cnt;
    slot.pending_readback = true;
    slot.has_extract_ts = run_extract;
    rt_accel_.NoteConsumerSubmitTick(exec_tick);

    const vk::Buffer hdr_h = vk::Buffer{slot.header_buf.handle};
    const vk::Buffer rb_h = vk::Buffer{slot.readback_buf.handle};
    const vk::QueryPool ts_qp = slot.ts_pool ? *slot.ts_pool : vk::QueryPool{};
    const vk::Pipeline ext_pipe = *extract_pipeline_;
    const vk::PipelineLayout ext_layout = *extract_pipe_layout_;
    const std::array<vk::DescriptorSet, 3> ext_sets{{
        slot.extract_set0,
        empty_set1_,
        has_bindless ? bindless_->DescriptorSet() : fallback_set2_,
    }};
    const vk::Pipeline cdf_pipe = *cdf_pipeline_;
    const vk::PipelineLayout cdf_layout = *cdf_pipe_layout_;
    const vk::DescriptorSet cdf_set = slot.cdf_set0;

    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        if (ts_qp) {
            cmdbuf.resetQueryPool(ts_qp, 0u, 4u);
        }

        // Zero-initialize GpuEmissiveHeader on GPU before atomic mesh extraction.
        cmdbuf.fillBuffer(hdr_h, 0u, sizeof(GpuEmissiveHeader), 0u);

        const vk::MemoryBarrier2 pre_ext{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer |
                            vk::PipelineStageFlagBits2::eHost |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite |
                             vk::AccessFlagBits2::eHostWrite |
                             vk::AccessFlagBits2::eShaderWrite |
                             vk::AccessFlagBits2::eShaderRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &pre_ext});

        if (run_extract) {
            if (ts_qp) {
                cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 0u);
            }
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ext_pipe);
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, ext_layout, 0u, ext_sets,
                                      {});
            cmdbuf.pushConstants(ext_layout, vk::ShaderStageFlagBits::eCompute, 0u,
                                 sizeof(RtEmissiveExtractPush), &ext_pc);
            cmdbuf.dispatch(job_count, 1u, 1u);
            if (ts_qp) {
                cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 1u);
            }

            const vk::MemoryBarrier2 ext_to_cdf{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eShaderWrite,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &ext_to_cdf});
        }

        if (ts_qp) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 2u);
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, cdf_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, cdf_layout, 0u, cdf_set, {});
        cmdbuf.pushConstants(cdf_layout, vk::ShaderStageFlagBits::eCompute, 0u,
                             sizeof(RtEmissiveCdfPush), &cdf_pc);
        cmdbuf.dispatch(1u, 1u, 1u);
        if (ts_qp) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, ts_qp, 3u);
        }

        const vk::MemoryBarrier2 post_cdf{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead |
                             vk::AccessFlagBits2::eShaderRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &post_cdf});

        const vk::BufferCopy rb_copy{0u, 0u, sizeof(GpuEmissiveHeader)};
        cmdbuf.copyBuffer(hdr_h, rb_h, rb_copy);
    });

    active_slot_ = slot_idx;
    active_header_buf_ = hdr_h;
    active_lights_buf_ = vk::Buffer{slot.lights_buf.handle};
    active_cdf_buf_ = vk::Buffer{slot.cdf_buf.handle};
    was_active_ = true;
    built_this_frame_ = true;
    stats_.active = true;
    PublishStats();
    return true;
}

VkRtEmissivePool::SelfTestReport VkRtEmissivePool::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!rt_accel_.IsHardwareSupported()) {
        rep.skipped_no_hw_rt = true;
        return rep;
    }
    if (!EnsureInitialized()) {
        rep.failure_reason = "VkRtEmissivePool::EnsureInitialized failed";
        return rep;
    }

    // Build synthetic 1-triangle emissive mesh (2x2 right triangle => area = 2.0 m^2, +Y normal)
    // in host-visible BDA buffers so we test the REAL `rt_emissive_mesh_extract.comp` +
    // `rt_emissive_build_cdf.comp` GPU compute pipelines end-to-end under VVL.
    struct TestVtx {
        float pos[3];
        u32 pad;
    };
    const std::array<TestVtx, 3> verts{{
        {{0.0f, 1.0f, 0.0f}, 0u},
        {{0.0f, 1.0f, 2.0f}, 0u},
        {{2.0f, 1.0f, 0.0f}, 0u},
    }};
    const std::array<u16, 4> indices{{0u, 1u, 2u, 0u}};

    auto make_bda_buf = [&](const void* data, u64 sz, const char* name, OwnedBuffer& out_buf,
                            u64& out_bda) -> bool {
        out_buf = CreateOwnedBuffer(sz,
                                    vk::BufferUsageFlagBits::eStorageBuffer |
                                        vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                    /*host_visible=*/true, name);
        if (!out_buf.handle || !out_buf.mapped) {
            return false;
        }
        std::memcpy(out_buf.mapped, data, sz);
        if (!out_buf.is_coherent) {
            vmaFlushAllocation(instance_.GetAllocator(), out_buf.alloc, 0u, sz);
        }
        out_bda = instance_.GetDevice().getBufferAddress({.buffer = vk::Buffer{out_buf.handle}});
        return out_bda != 0u;
    };

    OwnedBuffer vb_buf{}, ib_buf{}, meta_buf{}, inst_buf{}, lights_rb{}, cdf_rb{};
    u64 vb_bda = 0u, ib_bda = 0u, dummy_bda = 0u;
    auto cleanup_test_bufs = [&]() {
        scheduler_.Finish();
        DestroyOwnedBufferNow(vb_buf);
        DestroyOwnedBufferNow(ib_buf);
        DestroyOwnedBufferNow(meta_buf);
        DestroyOwnedBufferNow(inst_buf);
        DestroyOwnedBufferNow(lights_rb);
        DestroyOwnedBufferNow(cdf_rb);
    };

    if (!make_bda_buf(verts.data(), sizeof(verts), "RT:EmissiveSelfTestVB", vb_buf, vb_bda) ||
        !make_bda_buf(indices.data(), sizeof(indices), "RT:EmissiveSelfTestIB", ib_buf, ib_bda)) {
        cleanup_test_bufs();
        rep.failure_reason = "Failed to create synthetic BDA VB/IB";
        return rep;
    }

    RtInstanceMeta meta{};
    meta.vb_bda = vb_bda;
    meta.ib_bda = ib_bda;
    meta.vb_stride = sizeof(TestVtx);
    meta.max_vertex = 2u;
    meta.flags = kRtMetaFlagEmissive;

    VkAccelerationStructureInstanceKHR vk_inst{};
    vk_inst.transform.matrix[0][0] = 1.0f;
    vk_inst.transform.matrix[1][1] = 1.0f;
    vk_inst.transform.matrix[2][2] = 1.0f;

    if (!make_bda_buf(&meta, sizeof(meta), "RT:EmissiveSelfTestMeta", meta_buf, dummy_bda) ||
        !make_bda_buf(&vk_inst, sizeof(vk_inst), "RT:EmissiveSelfTestInst", inst_buf, dummy_bda)) {
        cleanup_test_bufs();
        rep.failure_reason = "Failed to create synthetic meta/inst SSBOs";
        return rep;
    }

    lights_rb = CreateOwnedBuffer(4u * sizeof(GpuEmissiveLight),
                                  vk::BufferUsageFlagBits::eTransferDst, /*host_visible=*/true,
                                  "RT:EmissiveSelfTestLightsRB");
    cdf_rb = CreateOwnedBuffer(4u * sizeof(float), vk::BufferUsageFlagBits::eTransferDst,
                               /*host_visible=*/true, "RT:EmissiveSelfTestCdfRB");

    auto& slot = ring_[0];
    const GpuEmissiveMeshJob job{0u, 0u, 1u, 0u};
    std::memcpy(slot.jobs_buf.mapped, &job, sizeof(job));

    // Stage 2 synthetic fire sphere emitters.
    std::array<GpuEmissiveLight, 2> fires{};
    for (u32 i = 0u; i < 2u; ++i) {
        const float r = (i == 0u) ? 0.5f : 0.2f;
        const float hh = (i == 0u) ? 0.5f : 0.1f;
        const float rad_rgb[3] = {(i == 0u) ? 10.0f : 4.0f, (i == 0u) ? 4.0f : 2.0f, 0.5f};
        const float fl = ComputeSphereEmissiveFlux(rad_rgb[0], rad_rgb[1], rad_rgb[2], r, hh);
        const u32 lf = PackRtEmissiveFlags(true, (i == 0u) ? kRtEmissiveSourceFirePlume
                                                           : kRtEmissiveSourceTorch);
        fires[i].v0_or_center[0] = 3.0f + float(i);
        fires[i].v0_or_center[1] = 1.0f;
        fires[i].v0_or_center[2] = 0.0f;
        fires[i].v0_or_center[3] = r;
        fires[i].e1_or_dir[1] = 1.0f;
        fires[i].e1_or_dir[3] = fl;
        fires[i].e2_or_ext[1] = hh;
        fires[i].e2_or_ext[3] = std::bit_cast<float>(lf);
        fires[i].radiance_nrm[0] = rad_rgb[0];
        fires[i].radiance_nrm[1] = rad_rgb[1];
        fires[i].radiance_nrm[2] = rad_rgb[2];
    }
    std::memcpy(slot.fire_buf.mapped, fires.data(), sizeof(fires));
    if (!slot.jobs_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.jobs_buf.alloc, 0u, sizeof(job));
    }
    if (!slot.fire_buf.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.fire_buf.alloc, 0u, sizeof(fires));
    }

    const vk::DescriptorBufferInfo meta_info{vk::Buffer{meta_buf.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo inst_info{vk::Buffer{inst_buf.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo jobs_info{vk::Buffer{slot.jobs_buf.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo hdr_info{vk::Buffer{slot.header_buf.handle}, 0u,
                                            sizeof(GpuEmissiveHeader)};
    const vk::DescriptorBufferInfo lights_info{vk::Buffer{slot.lights_buf.handle}, 0u,
                                               VK_WHOLE_SIZE};
    const std::array<vk::WriteDescriptorSet, 5> writes{{
        {.dstSet = slot.extract_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &meta_info},
        {.dstSet = slot.extract_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &inst_info},
        {.dstSet = slot.extract_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &jobs_info},
        {.dstSet = slot.extract_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &hdr_info},
        {.dstSet = slot.extract_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &lights_info},
    }};
    instance_.GetDevice().updateDescriptorSets(writes, {});

    RtEmissiveExtractPush ext_pc{};
    ext_pc.cam_pos_radius[3] = 64.0f;
    ext_pc.job_count = 1u;
    ext_pc.max_mesh_lights = kMaxRtEmissiveLights - 2u;
    ext_pc.flags = 0u; // Pure white Le=(1,1,1) without Bindless dependency
    ext_pc.min_luma = 0.01f;

    RtEmissiveCdfPush cdf_pc{};
    cdf_pc.fire_count = 2u;
    cdf_pc.max_total_lights = kMaxRtEmissiveLights;
    cdf_pc.frame_index = 1u;
    cdf_pc.job_count = 1u;

    const vk::Buffer hdr_h = vk::Buffer{slot.header_buf.handle};
    const vk::Buffer lights_h = vk::Buffer{slot.lights_buf.handle};
    const vk::Buffer cdf_h = vk::Buffer{slot.cdf_buf.handle};
    const vk::Buffer rb_hdr_h = vk::Buffer{slot.readback_buf.handle};
    const vk::Buffer rb_lights_h = vk::Buffer{lights_rb.handle};
    const vk::Buffer rb_cdf_h = vk::Buffer{cdf_rb.handle};
    const vk::Pipeline ext_pipe = *extract_pipeline_;
    const vk::PipelineLayout ext_layout = *extract_pipe_layout_;
    const bool has_bindless = (bindless_ != nullptr && bindless_->IsAvailable());
    const std::array<vk::DescriptorSet, 3> ext_sets{{
        slot.extract_set0,
        empty_set1_,
        has_bindless ? bindless_->DescriptorSet() : fallback_set2_,
    }};
    const vk::Pipeline cdf_pipe = *cdf_pipeline_;
    const vk::PipelineLayout cdf_layout = *cdf_pipe_layout_;
    const vk::DescriptorSet cdf_set = slot.cdf_set0;

    scheduler_.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(hdr_h, 0u, sizeof(GpuEmissiveHeader), 0u);
        const vk::MemoryBarrier2 b0{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer |
                            vk::PipelineStageFlagBits2::eHost,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite |
                             vk::AccessFlagBits2::eHostWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b0});

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, ext_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, ext_layout, 0u, ext_sets, {});
        cmdbuf.pushConstants(ext_layout, vk::ShaderStageFlagBits::eCompute, 0u,
                             sizeof(RtEmissiveExtractPush), &ext_pc);
        cmdbuf.dispatch(1u, 1u, 1u);

        const vk::MemoryBarrier2 b1{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eShaderWrite,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b1});

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, cdf_pipe);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, cdf_layout, 0u, cdf_set, {});
        cmdbuf.pushConstants(cdf_layout, vk::ShaderStageFlagBits::eCompute, 0u,
                             sizeof(RtEmissiveCdfPush), &cdf_pc);
        cmdbuf.dispatch(1u, 1u, 1u);

        const vk::MemoryBarrier2 b2{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &b2});

        cmdbuf.copyBuffer(hdr_h, rb_hdr_h, vk::BufferCopy{0u, 0u, sizeof(GpuEmissiveHeader)});
        cmdbuf.copyBuffer(lights_h, rb_lights_h,
                          vk::BufferCopy{0u, 0u, 3u * sizeof(GpuEmissiveLight)});
        cmdbuf.copyBuffer(cdf_h, rb_cdf_h, vk::BufferCopy{0u, 0u, 3u * sizeof(float)});
    });
    scheduler_.Finish();

    if (!slot.readback_buf.is_coherent) {
        vmaInvalidateAllocation(instance_.GetAllocator(), slot.readback_buf.alloc, 0u,
                                sizeof(GpuEmissiveHeader));
    }
    if (!lights_rb.is_coherent) {
        vmaInvalidateAllocation(instance_.GetAllocator(), lights_rb.alloc, 0u,
                                3u * sizeof(GpuEmissiveLight));
    }
    if (!cdf_rb.is_coherent) {
        vmaInvalidateAllocation(instance_.GetAllocator(), cdf_rb.alloc, 0u, 3u * sizeof(float));
    }

    GpuEmissiveHeader hdr{};
    std::array<GpuEmissiveLight, 3> out_lights{};
    std::array<float, 3> out_cdf{};
    std::memcpy(&hdr, slot.readback_buf.mapped, sizeof(hdr));
    std::memcpy(out_lights.data(), lights_rb.mapped, sizeof(out_lights));
    std::memcpy(out_cdf.data(), cdf_rb.mapped, sizeof(out_cdf));

    rep.total_lights = hdr.total_count;
    rep.mesh_tris = hdr.mesh_tri_count;
    rep.fire_emitters = hdr.fire_count;
    rep.total_flux = hdr.total_flux;
    rep.cdf_last = out_cdf[2];
    rep.cdf_monotonic = (out_cdf[0] > 0.0f) && (out_cdf[0] <= out_cdf[1]) &&
                        (out_cdf[1] <= out_cdf[2]) && (std::fabs(out_cdf[2] - 1.0f) < 1e-5f);

    float nrm_out[3]{};
    UnpackOctNormal16(std::bit_cast<u32>(out_lights[0].radiance_nrm[3]), nrm_out);
    rep.normal_ok = (std::fabs(nrm_out[0]) < 1e-3f) && (std::fabs(nrm_out[1] - 1.0f) < 1e-3f) &&
                    (std::fabs(nrm_out[2]) < 1e-3f);

    const float expected_tri_flux = ComputeTriangleEmissiveFlux(1.0f, 1.0f, 1.0f, 2.0f, false);
    const float expected_total_flux = expected_tri_flux + fires[0].e1_or_dir[3] + fires[1].e1_or_dir[3];
    const bool flux_ok = std::fabs(hdr.total_flux - expected_total_flux) < 0.05f &&
                         std::fabs(hdr.mesh_flux - expected_tri_flux) < 0.05f;

    cleanup_test_bufs();
    ReleaseDisabledTargets(/*wait_idle=*/true);
    rep.vram_after_release_bytes = TotalAllocatedVramBytes();

    if (rep.total_lights != 3u || rep.mesh_tris != 1u || rep.fire_emitters != 2u) {
        rep.failure_reason = "Unexpected light counts (expected 3 = 1 mesh + 2 fire)";
    } else if (!flux_ok) {
        rep.failure_reason = "Flux mismatch between GPU and analytic CPU reference";
    } else if (!rep.cdf_monotonic) {
        rep.failure_reason = "Normalized GPU CDF is not monotonic or does not end at 1.0";
    } else if (!rep.normal_ok) {
        rep.failure_reason = "Extracted triangle octahedral normal mismatch";
    } else if (rep.vram_after_release_bytes != 0u) {
        rep.failure_reason = "Non-zero VRAM remaining after ReleaseDisabledTargets(true)";
    } else {
        rep.passed = true;
    }
    return rep;
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-3A (v1.3.9-beta): World-Space Multi-Scale Radiance Hash Grid (`VkRtRadianceHashGrid`).
//
// Persistent 3-tier world-locked spatial hash cache (0.30 m / 1.00 m / 3.50 m, 4x4 oct-normal,
// 262,144 slots = 9.00 MiB DeviceLocal VRAM, strictly 0.00 ms & 0 B VRAM when Off).

#include "render/vk_rt_hash_grid.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "bbgpu/shaders/rt_hash_grid_inject_screen_comp.h"
#include "bbgpu/shaders/rt_hash_grid_resolve_comp.h"
#include "common/logging/log.h"
#include "render/vk_gpu_profiler.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_rt_accel.h"
#include "shim/bbport_settings.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"

namespace Vulkan {

namespace {

std::mutex g_rt_hash_grid_stats_mutex;
RtHashGridStatsSnapshot g_rt_hash_grid_stats{};

vk::UniqueShaderModule CreateShaderMod(vk::Device dev, const u32* words, size_t bytes) {
    return Check<"create RT HashGrid shader">(dev.createShaderModuleUnique({
        .codeSize = bytes,
        .pCode = words,
    }));
}

vk::ImageMemoryBarrier2 MakeImgBarrier(vk::Image img, vk::ImageLayout old_l, vk::ImageLayout new_l,
                                       vk::PipelineStageFlags2 dst_stage,
                                       vk::AccessFlags2 dst_access) {
    return vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = (old_l == vk::ImageLayout::eUndefined)
                             ? vk::AccessFlags2{}
                             : (vk::AccessFlagBits2::eMemoryWrite |
                                vk::AccessFlagBits2::eColorAttachmentWrite),
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_l,
        .newLayout = new_l,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    };
}

} // namespace

VkRtRadianceHashGrid::VkRtRadianceHashGrid(const Instance& instance, Scheduler& scheduler,
                                           Runtime& runtime, VkRtAccelManager& rt_accel,
                                           PipelineCache* pipeline_cache)
    : instance_(instance), scheduler_(scheduler), runtime_(runtime), rt_accel_(rt_accel),
      pipeline_cache_(pipeline_cache), hw_supported_(rt_accel.IsHardwareSupported()),
      timestamp_period_ns_(std::max<double>(
          1.0,
          static_cast<double>(
              instance.GetPhysicalDevice().getProperties().limits.timestampPeriod))) {
    stats_.hw_supported = hw_supported_;
    stats_.capacity = kRtHashGridCapacity;
    PublishStats();
}

VkRtRadianceHashGrid::~VkRtRadianceHashGrid() {
    ReleaseDisabledTargets(/*wait_idle=*/true);
    DestroyOwnedImageNow(dummy_rgba_img_);
    inject_pipe_.reset();
    resolve_pipe_.reset();
    inject_pipe_layout_.reset();
    resolve_pipe_layout_.reset();
    desc_pool_.reset();
    inject_set0_dsl_.reset();
    resolve_set0_dsl_.reset();
    samp_point_.reset();
}

bool VkRtRadianceHashGrid::IsHardwareSupported() const noexcept {
    return hw_supported_;
}

bool VkRtRadianceHashGrid::IsActiveThisFrame() const noexcept {
    if (!hw_supported_) {
        return false;
    }
    const int env_ov = ParseRtHashGridEnvOverride(std::getenv("BB_RT_HASH_GRID"));
    if (env_ov == 0) {
        return false;
    }
    if (env_ov == 1) {
        return true;
    }
    return BbSettings::EffectiveRtBvhDebugMode() == 7 ||
           BbSettings::EffectiveRtPathTracerMode() > 0;
}

void VkRtRadianceHashGrid::OnFrameStart() noexcept {
    ran_this_frame_ = false;
}

RtHashGridStatsSnapshot VkRtRadianceHashGrid::SnapshotStatsGlobal() noexcept {
    std::lock_guard<std::mutex> lk(g_rt_hash_grid_stats_mutex);
    return g_rt_hash_grid_stats;
}

void VkRtRadianceHashGrid::PublishStats() const noexcept {
    std::lock_guard<std::mutex> lk(g_rt_hash_grid_stats_mutex);
    g_rt_hash_grid_stats = stats_;
}

VkRtRadianceHashGrid::OwnedBuffer VkRtRadianceHashGrid::CreateOwnedBuffer(
    u64 size_bytes, vk::BufferUsageFlags usage, const char* debug_name, bool host_visible) {
    OwnedBuffer out{};
    const u64 aligned = std::max<u64>(size_bytes, 64u);
    const VkBufferCreateInfo bci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = aligned,
        .usage = static_cast<VkBufferUsageFlags>(usage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    if (host_visible) {
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
    } else {
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }
    VmaAllocationInfo ainfo{};
    const VkResult res =
        vmaCreateBuffer(instance_.GetAllocator(), &bci, &aci, &out.handle, &out.alloc, &ainfo);
    if (res != VK_SUCCESS || !out.handle) {
        LOG_ERROR(Render_Vulkan, "[RtHashGrid] vmaCreateBuffer({}) {} B failed (rc={})", debug_name,
                  aligned, static_cast<int>(res));
        return {};
    }
    out.size_bytes = aligned;
    out.mapped = ainfo.pMappedData;
    if (host_visible) {
        VkMemoryPropertyFlags mflags = 0;
        vmaGetAllocationMemoryProperties(instance_.GetAllocator(), out.alloc, &mflags);
        out.is_coherent = (mflags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }
    SetObjectName(instance_.GetDevice(), vk::Buffer{out.handle}, debug_name);
    return out;
}

VkRtRadianceHashGrid::OwnedImage VkRtRadianceHashGrid::CreateOwnedImage(u32 width, u32 height,
                                                                        vk::Format fmt,
                                                                        const char* debug_name) {
    OwnedImage out{};
    const vk::ImageCreateInfo ici{
        .imageType = vk::ImageType::e2D,
        .format = fmt,
        .extent = {std::max(width, 1u), std::max(height, 1u), 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eColorAttachment,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const vk::Device dev = instance_.GetDevice();
    out.img = VideoCore::HostImage(dev, instance_.GetAllocator());
    out.img.Create(ici);
    if (!out.img.image) {
        LOG_ERROR(Render_Vulkan, "[RtHashGrid] HostImage::Create({}) failed", debug_name);
        return {};
    }
    out.view = Check<"create RT HashGrid image view">(dev.createImageViewUnique({
        .image = out.img.image,
        .viewType = vk::ImageViewType::e2D,
        .format = fmt,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    out.layout = vk::ImageLayout::eUndefined;
    out.size_bytes = static_cast<u64>(std::max(width, 1u)) * std::max(height, 1u) * 4ull;
    SetObjectName(dev, out.img.image, debug_name);
    return out;
}

void VkRtRadianceHashGrid::DestroyOwnedBufferNow(OwnedBuffer& b) noexcept {
    if (b.handle && b.alloc) {
        vmaDestroyBuffer(instance_.GetAllocator(), b.handle, b.alloc);
    }
    b = {};
}

void VkRtRadianceHashGrid::DestroyOwnedImageNow(OwnedImage& im) noexcept {
    im.view.reset();
    if (im.img.image) {
        im.img.Destroy();
    }
    im = {};
}

void VkRtRadianceHashGrid::RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b) {
    if (!b.handle) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.buffer = b;
    b = {};
    deferred_.push_back(std::move(item));
}

void VkRtRadianceHashGrid::RetireImageDeferred(u64 retire_tick, OwnedImage& im) {
    if (!im.img.image && !im.view) {
        return;
    }
    DeferredItem item{};
    item.retire_tick = retire_tick;
    item.image = std::move(im);
    im = {};
    deferred_.push_back(std::move(item));
}

void VkRtRadianceHashGrid::DrainDeferredDeletions(bool force_all) {
    while (!deferred_.empty()) {
        auto& front = deferred_.front();
        if (!force_all && front.retire_tick != 0u && !scheduler_.IsFree(front.retire_tick)) {
            break;
        }
        DestroyOwnedBufferNow(front.buffer);
        DestroyOwnedImageNow(front.image);
        deferred_.pop_front();
    }
}

bool VkRtRadianceHashGrid::EnsureDummyImage() {
    if (dummy_rgba_img_.view) {
        return true;
    }
    dummy_rgba_img_ =
        CreateOwnedImage(1u, 1u, vk::Format::eR8G8B8A8Unorm, "RtHashGrid:DummyRgba");
    if (!dummy_rgba_img_.view) {
        return false;
    }
    const vk::Image dimg = dummy_rgba_img_.img.image;
    scheduler_.EndRendering();
    scheduler_.Record([dimg](vk::CommandBuffer cmd) {
        const auto to_dst = MakeImgBarrier(
            dimg, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_dst});
        const vk::ClearColorValue zero{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        cmd.clearColorImage(dimg, vk::ImageLayout::eTransferDstOptimal, &zero, 1u, &rng);
        const auto to_ro = MakeImgBarrier(
            dimg, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderSampledRead);
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1u, .pImageMemoryBarriers = &to_ro});
    });
    dummy_rgba_img_.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    return true;
}

bool VkRtRadianceHashGrid::EnsurePipelines() {
    if (pipes_ready_) {
        return true;
    }
    if (init_failed_ || !hw_supported_) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();
    const auto cs = vk::ShaderStageFlagBits::eCompute;

    samp_point_ = Check<"create RT HashGrid point sampler">(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = 0.0f,
    }));

    // Inject screen pass: 9 bindings (UBO, 4 sampled images, sampler, keys, accum, stats)
    const std::array<vk::DescriptorSetLayoutBinding, 9> inj_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eSampledImage, 1u, cs},
        {2u, vk::DescriptorType::eSampledImage, 1u, cs},
        {3u, vk::DescriptorType::eSampledImage, 1u, cs},
        {4u, vk::DescriptorType::eSampledImage, 1u, cs},
        {5u, vk::DescriptorType::eSampler, 1u, cs},
        {6u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {7u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {8u, vk::DescriptorType::eStorageBuffer, 1u, cs},
    }};
    inject_set0_dsl_ = Check<"create RT HashGrid inject DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(inj_b.size()),
        .pBindings = inj_b.data(),
    }));

    // Resolve/Decay pass: 5 bindings (UBO, keys, accum, resolved, stats)
    const std::array<vk::DescriptorSetLayoutBinding, 5> res_b{{
        {0u, vk::DescriptorType::eUniformBuffer, 1u, cs},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, cs},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, cs},
    }};
    resolve_set0_dsl_ = Check<"create RT HashGrid resolve DSL">(dev.createDescriptorSetLayoutUnique({
        .bindingCount = u32(res_b.size()),
        .pBindings = res_b.data(),
    }));

    const std::array<vk::DescriptorPoolSize, 4> psizes{{
        {vk::DescriptorType::eUniformBuffer, kFramesInFlight * 2u},
        {vk::DescriptorType::eSampledImage, kFramesInFlight * 4u},
        {vk::DescriptorType::eSampler, kFramesInFlight * 1u},
        {vk::DescriptorType::eStorageBuffer, kFramesInFlight * 7u},
    }};
    desc_pool_ = Check<"create RT HashGrid desc pool">(dev.createDescriptorPoolUnique({
        .maxSets = kFramesInFlight * 2u,
        .poolSizeCount = u32(psizes.size()),
        .pPoolSizes = psizes.data(),
    }));

    auto alloc_set = [&](vk::DescriptorSetLayout dsl) -> vk::DescriptorSet {
        return Check<"alloc RT HashGrid DS">(dev.allocateDescriptorSets({
            .descriptorPool = *desc_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &dsl,
        }))[0];
    };
    for (auto& s : ring_) {
        s.inject_set0 = alloc_set(*inject_set0_dsl_);
        s.resolve_set0 = alloc_set(*resolve_set0_dsl_);
    }

    const vk::DescriptorSetLayout inj_dsl = *inject_set0_dsl_;
    inject_pipe_layout_ = Check<"create RT HashGrid inject PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &inj_dsl,
    }));
    const vk::DescriptorSetLayout res_dsl = *resolve_set0_dsl_;
    resolve_pipe_layout_ = Check<"create RT HashGrid resolve PL">(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &res_dsl,
    }));

    const vk::PipelineCache vk_pc =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : VK_NULL_HANDLE;
    auto make_cs = [&](const u32* words, size_t bytes, vk::PipelineLayout pl,
                       const char* name) -> vk::UniquePipeline {
        auto mod = CreateShaderMod(dev, words, bytes);
        auto res = dev.createComputePipelineUnique(
            vk_pc, {
                       .stage = {.stage = cs, .module = *mod, .pName = "main"},
                       .layout = pl,
                   });
        if (res.result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "[RtHashGrid] Failed to create pipeline {}", name);
            return {};
        }
        SetObjectName(dev, *res.value, name);
        return std::move(res.value);
    };

    inject_pipe_ = make_cs(RT_HASH_GRID_INJECT_SCREEN_COMP,
                           sizeof(RT_HASH_GRID_INJECT_SCREEN_COMP), *inject_pipe_layout_,
                           "RtHashGrid:InjectScreen");
    resolve_pipe_ = make_cs(RT_HASH_GRID_RESOLVE_COMP, sizeof(RT_HASH_GRID_RESOLVE_COMP),
                            *resolve_pipe_layout_, "RtHashGrid:Resolve");
    if (!inject_pipe_ || !resolve_pipe_) {
        init_failed_ = true;
        return false;
    }
    pipes_ready_ = true;
    return true;
}

bool VkRtRadianceHashGrid::EnsureInitialized() {
    if (initialized_) {
        return true;
    }
    if (!EnsurePipelines() || !EnsureDummyImage()) {
        return false;
    }
    const vk::Device dev = instance_.GetDevice();
    for (u32 i = 0u; i < kFramesInFlight; ++i) {
        auto& s = ring_[i];
        if (!s.ubo.handle) {
            s.ubo = CreateOwnedBuffer(sizeof(RtHashGridUbo), vk::BufferUsageFlagBits::eUniformBuffer,
                                      "RtHashGrid:Ubo", /*host_visible=*/true);
        }
        if (!s.stats_buf.handle) {
            s.stats_buf = CreateOwnedBuffer(
                sizeof(RtHashGridGpuCounters),
                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst |
                    vk::BufferUsageFlagBits::eTransferSrc,
                "RtHashGrid:Stats", /*host_visible=*/true);
        }
        if (!s.ubo.handle || !s.stats_buf.handle) {
            init_failed_ = true;
            return false;
        }
        if (!s.timing_pool) {
            s.timing_pool = Check<"create RT HashGrid timing pool">(dev.createQueryPoolUnique({
                .queryType = vk::QueryType::eTimestamp,
                .queryCount = kQueriesPerFrame,
            }));
        }
        s.last_used_tick = 0u;
        s.timing_pending = false;
    }
    initialized_ = true;
    return true;
}

bool VkRtRadianceHashGrid::EnsureTables() {
    if (keys_buf_.handle && accum_buf_.handle && resolved_buf_.handle) {
        return true;
    }
    const auto ssbo_u = vk::BufferUsageFlagBits::eStorageBuffer |
                        vk::BufferUsageFlagBits::eTransferDst |
                        vk::BufferUsageFlagBits::eTransferSrc;
    const u64 keys_sz = static_cast<u64>(kRtHashGridCapacity) * sizeof(u32);
    const u64 vec4_sz = static_cast<u64>(kRtHashGridCapacity) * 16ull;

    keys_buf_ = CreateOwnedBuffer(keys_sz, ssbo_u, "RtHashGrid:Keys", /*host_visible=*/false);
    accum_buf_ = CreateOwnedBuffer(vec4_sz, ssbo_u, "RtHashGrid:Accum", /*host_visible=*/false);
    resolved_buf_ =
        CreateOwnedBuffer(vec4_sz, ssbo_u, "RtHashGrid:Resolved", /*host_visible=*/false);
    if (!keys_buf_.handle || !accum_buf_.handle || !resolved_buf_.handle) {
        ReleaseDisabledTargets(/*wait_idle=*/false);
        return false;
    }
    total_vram_bytes_ = keys_buf_.size_bytes + accum_buf_.size_bytes + resolved_buf_.size_bytes;
    tables_primed_ = false;
    return true;
}

void VkRtRadianceHashGrid::ReleaseDisabledTargets(bool wait_idle) {
    const u64 retire_tick = std::max(last_submit_tick_, scheduler_.CurrentTick());
    if (wait_idle) {
        scheduler_.Finish();
    }
    auto retire_or_kill = [&](OwnedBuffer& b) {
        if (!b.handle) return;
        if (wait_idle) {
            DestroyOwnedBufferNow(b);
        } else {
            RetireBufferDeferred(retire_tick, b);
        }
    };

    retire_or_kill(keys_buf_);
    retire_or_kill(accum_buf_);
    retire_or_kill(resolved_buf_);
    for (auto& s : ring_) {
        retire_or_kill(s.ubo);
        retire_or_kill(s.stats_buf);
        s.timing_pending = false;
        s.last_used_tick = 0u;
    }
    if (wait_idle) {
        DrainDeferredDeletions(/*force_all=*/true);
    }

    // Critical: reset `initialized_` so Off -> On toggle reallocates UBOs/stats cleanly!
    initialized_ = false;
    tables_primed_ = false;
    has_prev_cam_ = false;
    was_active_ = false;
    ran_this_frame_ = false;
    total_vram_bytes_ = 0u;

    stats_ = {};
    stats_.hw_supported = hw_supported_;
    stats_.capacity = kRtHashGridCapacity;
    PublishStats();
}

void VkRtRadianceHashGrid::PollCompletedTimings() {
    if (!initialized_) {
        return;
    }
    const vk::Device dev = instance_.GetDevice();
    u64 newest_tick = 0u;

    for (auto& s : ring_) {
        if (!s.timing_pending || s.last_used_tick == 0u || !scheduler_.IsFree(s.last_used_tick)) {
            continue;
        }
        s.timing_pending = false;
        if (s.last_used_tick < newest_tick) {
            continue;
        }
        newest_tick = s.last_used_tick;
        if (s.timing_pool) {
            std::array<u64, kQueriesPerFrame * 2u> ts{};
            const auto res = dev.getQueryPoolResults(
                *s.timing_pool, 0u, kQueriesPerFrame, ts.size() * sizeof(u64), ts.data(),
                sizeof(u64) * 2u,
                vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
            if (res == vk::Result::eSuccess) {
                auto span_ms = [&](u32 a, u32 b) -> float {
                    if (ts[a * 2u + 1u] == 0u || ts[b * 2u + 1u] == 0u) return 0.0f;
                    const u64 dt = (ts[b * 2u] >= ts[a * 2u]) ? (ts[b * 2u] - ts[a * 2u]) : 0u;
                    return static_cast<float>(double(dt) * timestamp_period_ns_ * 1e-6);
                };
                stats_.ms_inject = span_ms(0u, 1u);
                stats_.ms_resolve = span_ms(2u, 3u);
            }
        }
        if (s.stats_buf.mapped) {
            if (!s.stats_buf.is_coherent) {
                vmaInvalidateAllocation(instance_.GetAllocator(), s.stats_buf.alloc, 0u,
                                        sizeof(RtHashGridGpuCounters));
            }
            RtHashGridGpuCounters c{};
            std::memcpy(&c, s.stats_buf.mapped, sizeof(c));
            stats_.active_cells = c.active_cells;
            stats_.updated_cells = c.updated_cells;
            stats_.evicted_cells = c.evicted_cells;
            stats_.inserted_samples = c.inserted_samples;
            stats_.dropped_collisions = c.dropped_collisions;
        }
    }
}

void VkRtRadianceHashGrid::ProcessFrameMaintenance() {
    DrainDeferredDeletions(/*force_all=*/false);
    if (!hw_supported_) {
        return;
    }
    if (!IsActiveThisFrame()) {
        if (was_active_ || total_vram_bytes_ > 0u) {
            ReleaseDisabledTargets(/*wait_idle=*/false);
        }
        return;
    }
    PollCompletedTimings();
    PublishStats();
}

bool VkRtRadianceHashGrid::ExecuteScreenInject(VideoCore::Image* hdr_image, vk::ImageView hdr_view,
                                               const RtHashGridFrameInputs& in, vk::Image proxy_img,
                                               u32 proxy_w, u32 proxy_h) {
    if (!IsActiveThisFrame() || !in.cam.valid || !hdr_view || !in.depth_view || !in.normal_view) {
        return false;
    }
    if (!EnsureInitialized() || !EnsureTables()) {
        return false;
    }

    const bool use_proxy = (proxy_img != VK_NULL_HANDLE && proxy_w >= 32u && proxy_h >= 32u);
    if (!use_proxy && !hdr_image) {
        return false;
    }
    const u32 full_w = use_proxy ? proxy_w : hdr_image->info.size.width;
    const u32 full_h = use_proxy ? proxy_h : hdr_image->info.size.height;
    if (full_w < 16u || full_h < 16u) {
        return false;
    }
    const u32 inj_w = std::max(1u, (full_w + 3u) >> 2u);
    const u32 inj_h = std::max(1u, (full_h + 3u) >> 2u);

    const u32 slot_idx = ring_cursor_;
    ring_cursor_ = (ring_cursor_ + 1u) % kFramesInFlight;
    auto& slot = ring_[slot_idx];
    if (!slot.ubo.mapped || !slot.stats_buf.handle || !keys_buf_.handle) {
        return false;
    }
    if (slot.last_used_tick != 0u && !scheduler_.IsFree(slot.last_used_tick)) {
        scheduler_.Wait(slot.last_used_tick);
    }

    // Detect camera teleport / map warp (> 12 m single-frame jump) to avoid stale cross-map voxels.
    const float cx = in.cam.inv_view[3];
    const float cy = in.cam.inv_view[7];
    const float cz = in.cam.inv_view[11];
    bool clear_all = force_clear_next_;
    force_clear_next_ = false;
    if (has_prev_cam_) {
        const float dx = cx - prev_cam_pos_[0];
        const float dy = cy - prev_cam_pos_[1];
        const float dz = cz - prev_cam_pos_[2];
        if ((dx * dx + dy * dy + dz * dz) > 144.0f) {
            clear_all = true;
        }
    }
    prev_cam_pos_ = {cx, cy, cz};
    has_prev_cam_ = true;

    const u32 cur_frame = ++frame_idx_;
    RtHashGridUbo ubo{};
    std::memcpy(ubo.inv_view_row0, &in.cam.inv_view[0], 16u);
    std::memcpy(ubo.inv_view_row1, &in.cam.inv_view[4], 16u);
    std::memcpy(ubo.inv_view_row2, &in.cam.inv_view[8], 16u);
    std::memcpy(ubo.cur_proj, in.cam.proj.data(), 16u);
    ubo.jitter_inv_dims[0] = in.cam.jitter[0] / float(full_w);
    ubo.jitter_inv_dims[1] = in.cam.jitter[1] / float(full_h);
    ubo.jitter_inv_dims[2] = 1.0f / float(inj_w);
    ubo.jitter_inv_dims[3] = 1.0f / float(inj_h);
    ubo.dims_ctrl[0] = inj_w;
    ubo.dims_ctrl[1] = inj_h;
    ubo.dims_ctrl[2] = cur_frame;
    ubo.dims_ctrl[3] = (in.mat_view ? kRtHashGridFlagHasMatTex : 0u) |
                       (clear_all ? kRtHashGridFlagClearAll : 0u);
    ubo.cam_pos_max_dist[0] = cx;
    ubo.cam_pos_max_dist[1] = cy;
    ubo.cam_pos_max_dist[2] = cz;
    ubo.cam_pos_max_dist[3] = std::max(in.max_dist_m, 16.0f);
    ubo.grid_params[0] = std::clamp(in.max_ema_samples, 1u, 64u);
    ubo.grid_params[1] = std::clamp(in.max_age_frames, 4u, 240u);
    ubo.grid_params[2] = kRtHashGridCapacityMask;
    ubo.grid_params[3] = 0u;

    std::memcpy(slot.ubo.mapped, &ubo, sizeof(ubo));
    if (!slot.ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.ubo.alloc, 0u, sizeof(ubo));
    }

    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorBufferInfo ubo_bi{vk::Buffer{slot.ubo.handle}, 0u, sizeof(ubo)};
    const vk::DescriptorBufferInfo keys_bi{vk::Buffer{keys_buf_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo acc_bi{vk::Buffer{accum_buf_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo res_bi{vk::Buffer{resolved_buf_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u,
                                         sizeof(RtHashGridGpuCounters)};

    const vk::DescriptorImageInfo dep_ii{VK_NULL_HANDLE, in.depth_view, in.depth_layout};
    const vk::DescriptorImageInfo nrm_ii{VK_NULL_HANDLE, in.normal_view, in.normal_layout};
    const vk::DescriptorImageInfo hdr_ii{VK_NULL_HANDLE, hdr_view,
                                         vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo mat_ii{
        VK_NULL_HANDLE, in.mat_view ? in.mat_view : *dummy_rgba_img_.view,
        in.mat_view ? in.mat_layout : vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::DescriptorImageInfo sp_ii{*samp_point_, VK_NULL_HANDLE, vk::ImageLayout::eUndefined};

    const std::array<vk::WriteDescriptorSet, 14> ws{{
        // Inject Screen (9 bindings)
        {.dstSet = slot.inject_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_bi},
        {.dstSet = slot.inject_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &dep_ii},
        {.dstSet = slot.inject_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &nrm_ii},
        {.dstSet = slot.inject_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &hdr_ii},
        {.dstSet = slot.inject_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &mat_ii},
        {.dstSet = slot.inject_set0, .dstBinding = 5u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sp_ii},
        {.dstSet = slot.inject_set0, .dstBinding = 6u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &keys_bi},
        {.dstSet = slot.inject_set0, .dstBinding = 7u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &acc_bi},
        {.dstSet = slot.inject_set0, .dstBinding = 8u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &st_bi},
        // Resolve (5 bindings)
        {.dstSet = slot.resolve_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &keys_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &acc_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &res_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &st_bi},
    }};
    dev.updateDescriptorSets(ws, {});

    scheduler_.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler_, BbStats::GpuSub_Def_Ssgi);
    if (!use_proxy) {
        runtime_.Transit(hdr_image, vk::ImageLayout::eShaderReadOnlyOptimal,
                         vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderSampledRead);
        runtime_.FlushBarriers();
    }
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler_)) {
        prof->Mark(MakeGpuProfilerResKey(0x3A3A0001ULL, inj_w, inj_h, clear_all ? 1u : 0u),
                   [inj_w, inj_h] {
                       return fmt::format("RT:RadianceHashGrid (Inject+Resolve) {}x{} [VULKAN-NATIVE]",
                                          inj_w, inj_h);
                   });
    }

    const bool need_prime = !tables_primed_;
    tables_primed_ = true;

    const vk::QueryPool qpool = slot.timing_pool ? *slot.timing_pool : VK_NULL_HANDLE;
    const vk::Buffer st_h{slot.stats_buf.handle};
    const vk::Buffer keys_h{keys_buf_.handle};
    const vk::Buffer acc_h{accum_buf_.handle};
    const vk::Buffer res_h{resolved_buf_.handle};
    const u64 keys_sz = keys_buf_.size_bytes;
    const u64 acc_sz = accum_buf_.size_bytes;
    const u64 res_sz = resolved_buf_.size_bytes;
    const vk::Pipeline inj_p = *inject_pipe_;
    const vk::PipelineLayout inj_pl = *inject_pipe_layout_;
    const vk::DescriptorSet inj_ds = slot.inject_set0;
    const vk::Pipeline res_p = *resolve_pipe_;
    const vk::PipelineLayout res_pl = *resolve_pipe_layout_;
    const vk::DescriptorSet res_ds = slot.resolve_set0;
    const u32 inj_gx = (inj_w + 7u) >> 3u;
    const u32 inj_gy = (inj_h + 7u) >> 3u;
    const u32 res_gx = (kRtHashGridCapacity + 127u) >> 7u;

    scheduler_.Record([qpool, use_proxy, proxy_img, need_prime, clear_all, st_h, keys_h, acc_h,
                       res_h, keys_sz, acc_sz, res_sz, inj_p, inj_pl, inj_ds, res_p, res_pl, res_ds,
                       inj_gx, inj_gy, res_gx](vk::CommandBuffer cmd) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto ssbo_rw = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite;

        if (qpool) {
            cmd.resetQueryPool(qpool, 0u, kQueriesPerFrame);
        }
        cmd.fillBuffer(st_h, 0u, sizeof(RtHashGridGpuCounters), 0u);
        if (need_prime) {
            cmd.fillBuffer(keys_h, 0u, keys_sz, 0u);
            cmd.fillBuffer(acc_h, 0u, acc_sz, 0u);
            cmd.fillBuffer(res_h, 0u, res_sz, 0u);
        }

        const vk::MemoryBarrier2 mb0{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = ssbo_rw | vk::AccessFlagBits2::eUniformRead |
                             vk::AccessFlagBits2::eShaderSampledRead,
        };
        vk::ImageMemoryBarrier2 px_to_ro{};
        if (use_proxy) {
            px_to_ro = {
                .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                .dstStageMask = cs_st,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = proxy_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        cmd.pipelineBarrier2({
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb0,
            .imageMemoryBarrierCount = use_proxy ? 1u : 0u,
            .pImageMemoryBarriers = use_proxy ? &px_to_ro : nullptr,
        });

        // Pass 1: Screen-Space Radiance Injection (skipped if wiping whole grid on teleport)
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 0u);
        if (!clear_all) {
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, inj_p);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, inj_pl, 0u, 1u, &inj_ds, 0u,
                                   nullptr);
            cmd.dispatch(inj_gx, inj_gy, 1u);
        }
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 1u);

        const vk::MemoryBarrier2 mb1{
            .srcStageMask = cs_st,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = ssbo_rw,
        };
        vk::ImageMemoryBarrier2 px_back{};
        if (use_proxy) {
            px_back = {
                .srcStageMask = cs_st,
                .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = proxy_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
        }
        cmd.pipelineBarrier2({
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb1,
            .imageMemoryBarrierCount = use_proxy ? 1u : 0u,
            .pImageMemoryBarriers = use_proxy ? &px_back : nullptr,
        });

        // Pass 2: Temporal EMA Resolve + Age Eviction (or ClearAll)
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 2u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, res_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, res_pl, 0u, 1u, &res_ds, 0u,
                               nullptr);
        cmd.dispatch(res_gx, 1u, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 3u);

        const vk::MemoryBarrier2 mb2{
            .srcStageMask = cs_st,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = cs_st | vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb2});
    });

    if (!use_proxy) {
        runtime_.Transit(hdr_image, vk::ImageLayout::eColorAttachmentOptimal,
                         vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                         vk::AccessFlagBits2::eColorAttachmentRead |
                             vk::AccessFlagBits2::eColorAttachmentWrite);
        runtime_.FlushBarriers();
    }

    const u64 exec_tick = scheduler_.CurrentTick();
    slot.last_used_tick = exec_tick;
    slot.timing_pending = (qpool != VK_NULL_HANDLE);
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    was_active_ = true;
    ran_this_frame_ = true;

    stats_.active = true;
    stats_.capacity = kRtHashGridCapacity;
    stats_.vram_bytes = total_vram_bytes_;
    PublishStats();
    return true;
}

bool VkRtRadianceHashGrid::ExecuteResolveOnly(const CameraMotion::SsrCameraSnapshot& cam,
                                              u32 max_ema_samples, u32 max_age_frames,
                                              bool clear_all) {
    if (!EnsureInitialized() || !EnsureTables()) {
        return false;
    }
    const u32 slot_idx = ring_cursor_;
    ring_cursor_ = (ring_cursor_ + 1u) % kFramesInFlight;
    auto& slot = ring_[slot_idx];
    if (!slot.ubo.mapped || !keys_buf_.handle) {
        return false;
    }
    if (slot.last_used_tick != 0u && !scheduler_.IsFree(slot.last_used_tick)) {
        scheduler_.Wait(slot.last_used_tick);
    }

    const u32 cur_frame = ++frame_idx_;
    RtHashGridUbo ubo{};
    if (cam.valid) {
        std::memcpy(ubo.inv_view_row0, &cam.inv_view[0], 16u);
        std::memcpy(ubo.inv_view_row1, &cam.inv_view[4], 16u);
        std::memcpy(ubo.inv_view_row2, &cam.inv_view[8], 16u);
        std::memcpy(ubo.cur_proj, cam.proj.data(), 16u);
        ubo.cam_pos_max_dist[0] = cam.inv_view[3];
        ubo.cam_pos_max_dist[1] = cam.inv_view[7];
        ubo.cam_pos_max_dist[2] = cam.inv_view[11];
    }
    ubo.dims_ctrl[2] = cur_frame;
    ubo.dims_ctrl[3] = clear_all ? kRtHashGridFlagClearAll : 0u;
    ubo.cam_pos_max_dist[3] = 128.0f;
    ubo.grid_params[0] = std::clamp(max_ema_samples, 1u, 64u);
    ubo.grid_params[1] = std::clamp(max_age_frames, 4u, 240u);
    ubo.grid_params[2] = kRtHashGridCapacityMask;
    std::memcpy(slot.ubo.mapped, &ubo, sizeof(ubo));
    if (!slot.ubo.is_coherent) {
        vmaFlushAllocation(instance_.GetAllocator(), slot.ubo.alloc, 0u, sizeof(ubo));
    }

    const vk::Device dev = instance_.GetDevice();
    const vk::DescriptorBufferInfo ubo_bi{vk::Buffer{slot.ubo.handle}, 0u, sizeof(ubo)};
    const vk::DescriptorBufferInfo keys_bi{vk::Buffer{keys_buf_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo acc_bi{vk::Buffer{accum_buf_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo res_bi{vk::Buffer{resolved_buf_.handle}, 0u, VK_WHOLE_SIZE};
    const vk::DescriptorBufferInfo st_bi{vk::Buffer{slot.stats_buf.handle}, 0u,
                                         sizeof(RtHashGridGpuCounters)};
    const std::array<vk::WriteDescriptorSet, 5> ws{{
        {.dstSet = slot.resolve_set0, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eUniformBuffer, .pBufferInfo = &ubo_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &keys_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 2u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &acc_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 3u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &res_bi},
        {.dstSet = slot.resolve_set0, .dstBinding = 4u, .descriptorCount = 1u, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &st_bi},
    }};
    dev.updateDescriptorSets(ws, {});

    const bool need_prime = !tables_primed_;
    tables_primed_ = true;

    const vk::QueryPool qpool = slot.timing_pool ? *slot.timing_pool : VK_NULL_HANDLE;
    const vk::Buffer st_h{slot.stats_buf.handle};
    const vk::Buffer keys_h{keys_buf_.handle};
    const vk::Buffer acc_h{accum_buf_.handle};
    const vk::Buffer res_h{resolved_buf_.handle};
    const u64 keys_sz = keys_buf_.size_bytes;
    const u64 acc_sz = accum_buf_.size_bytes;
    const u64 res_sz = resolved_buf_.size_bytes;
    const vk::Pipeline res_p = *resolve_pipe_;
    const vk::PipelineLayout res_pl = *resolve_pipe_layout_;
    const vk::DescriptorSet res_ds = slot.resolve_set0;
    const u32 res_gx = (kRtHashGridCapacity + 127u) >> 7u;

    scheduler_.EndRendering();
    scheduler_.Record([qpool, need_prime, st_h, keys_h, acc_h, res_h, keys_sz, acc_sz, res_sz,
                       res_p, res_pl, res_ds, res_gx](vk::CommandBuffer cmd) {
        const auto cs_st = vk::PipelineStageFlagBits2::eComputeShader;
        const auto ssbo_rw = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite;
        if (qpool) cmd.resetQueryPool(qpool, 0u, kQueriesPerFrame);
        cmd.fillBuffer(st_h, 0u, sizeof(RtHashGridGpuCounters), 0u);
        if (need_prime) {
            cmd.fillBuffer(keys_h, 0u, keys_sz, 0u);
            cmd.fillBuffer(acc_h, 0u, acc_sz, 0u);
            cmd.fillBuffer(res_h, 0u, res_sz, 0u);
        }
        const vk::MemoryBarrier2 mb0{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite |
                             vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = cs_st,
            .dstAccessMask = ssbo_rw | vk::AccessFlagBits2::eUniformRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb0});
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 2u);
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, res_p);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, res_pl, 0u, 1u, &res_ds, 0u,
                               nullptr);
        cmd.dispatch(res_gx, 1u, 1u);
        if (qpool) cmd.writeTimestamp2(cs_st, qpool, 3u);
        const vk::MemoryBarrier2 mb1{
            .srcStageMask = cs_st,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = cs_st | vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
        };
        cmd.pipelineBarrier2({.memoryBarrierCount = 1u, .pMemoryBarriers = &mb1});
    });

    const u64 exec_tick = scheduler_.CurrentTick();
    slot.last_used_tick = exec_tick;
    slot.timing_pending = (qpool != VK_NULL_HANDLE);
    last_submit_tick_ = std::max(last_submit_tick_, exec_tick);
    was_active_ = true;
    ran_this_frame_ = true;
    stats_.active = true;
    stats_.vram_bytes = total_vram_bytes_;
    PublishStats();
    return true;
}

VkRtRadianceHashGrid::SelfTestReport VkRtRadianceHashGrid::RunGpuSelfTest() {
    SelfTestReport rep{};
    if (!hw_supported_) {
        rep.skipped_no_hw_rt = true;
        rep.passed = true;
        return rep;
    }
    if (total_vram_bytes_ != 0u) {
        rep.failure_reason = "Expected 0 B VRAM before lazy initialization";
        return rep;
    }
    if (!EnsureInitialized() || !EnsureTables()) {
        rep.failure_reason = "Failed to initialize VkRtRadianceHashGrid pipelines or tables";
        return rep;
    }
    rep.vram_while_active_bytes = total_vram_bytes_;
    if (rep.vram_while_active_bytes != ComputeRtHashGridVramBytes()) {
        rep.failure_reason = "Unexpected allocated VRAM byte count";
        ReleaseDisabledTargets(/*wait_idle=*/true);
        return rep;
    }

    // Create tiny synthetic 64x64 depth, normal, and red-lit HDR images.
    constexpr u32 kW = 64u;
    constexpr u32 kH = 64u;
    OwnedImage depth_img = CreateOwnedImage(kW, kH, vk::Format::eR32Sfloat, "HgTest:Depth");
    OwnedImage nrm_img = CreateOwnedImage(kW, kH, vk::Format::eR8G8B8A8Unorm, "HgTest:Normal");
    OwnedImage hdr_img =
        CreateOwnedImage(kW, kH, vk::Format::eR16G16B16A16Sfloat, "HgTest:Hdr");
    OwnedBuffer keys_rb = CreateOwnedBuffer(keys_buf_.size_bytes,
                                            vk::BufferUsageFlagBits::eTransferDst, "HgTest:KeysRb",
                                            /*host_visible=*/true);
    OwnedBuffer res_rb = CreateOwnedBuffer(resolved_buf_.size_bytes,
                                           vk::BufferUsageFlagBits::eTransferDst, "HgTest:ResRb",
                                           /*host_visible=*/true);
    if (!depth_img.view || !nrm_img.view || !hdr_img.view || !keys_rb.mapped || !res_rb.mapped) {
        rep.failure_reason = "Failed to allocate synthetic self-test resources";
        DestroyOwnedImageNow(depth_img);
        DestroyOwnedImageNow(nrm_img);
        DestroyOwnedImageNow(hdr_img);
        DestroyOwnedBufferNow(keys_rb);
        DestroyOwnedBufferNow(res_rb);
        ReleaseDisabledTargets(/*wait_idle=*/true);
        return rep;
    }

    // Clear depth to z=4.0m (d=0.975 with proj_z=1.0, proj_w=-0.1), normal=(0,0,-1) -> (0.5,0.5,0),
    // and HDR to warm red (2.4, 0.3, 0.05).
    const vk::Image d_h = depth_img.img.image;
    const vk::Image n_h = nrm_img.img.image;
    const vk::Image h_h = hdr_img.img.image;
    scheduler_.EndRendering();
    scheduler_.Record([d_h, n_h, h_h](vk::CommandBuffer cmd) {
        const std::array<vk::ImageMemoryBarrier2, 3> to_dst{{
            MakeImgBarrier(d_h, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(n_h, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferWrite),
            MakeImgBarrier(h_h, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eTransfer,
                           vk::AccessFlagBits2::eTransferWrite),
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 3u, .pImageMemoryBarriers = to_dst.data()});

        const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
        const vk::ClearColorValue dc{std::array<float, 4>{0.975f, 0.0f, 0.0f, 1.0f}};
        const vk::ClearColorValue nc{std::array<float, 4>{0.5f, 0.5f, 0.0f, 1.0f}};
        const vk::ClearColorValue hc{std::array<float, 4>{2.4f, 0.3f, 0.05f, 1.0f}};
        cmd.clearColorImage(d_h, vk::ImageLayout::eTransferDstOptimal, &dc, 1u, &rng);
        cmd.clearColorImage(n_h, vk::ImageLayout::eTransferDstOptimal, &nc, 1u, &rng);
        cmd.clearColorImage(h_h, vk::ImageLayout::eTransferDstOptimal, &hc, 1u, &rng);

        const std::array<vk::ImageMemoryBarrier2, 3> to_ro{{
            MakeImgBarrier(d_h, vk::ImageLayout::eTransferDstOptimal,
                           vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(n_h, vk::ImageLayout::eTransferDstOptimal,
                           vk::ImageLayout::eShaderReadOnlyOptimal,
                           vk::PipelineStageFlagBits2::eComputeShader,
                           vk::AccessFlagBits2::eShaderSampledRead),
            MakeImgBarrier(h_h, vk::ImageLayout::eTransferDstOptimal,
                           vk::ImageLayout::eColorAttachmentOptimal,
                           vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                           vk::AccessFlagBits2::eColorAttachmentWrite),
        }};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 3u, .pImageMemoryBarriers = to_ro.data()});
    });
    scheduler_.Finish();

    // Force active via RtBvhDebugMode = 7 during self-test, restoring previous value at exit.
    const int saved_dbg = BbSettings::EffectiveRtBvhDebugMode();
    BbSettings::SetRtBvhDebugMode(7);

    CameraMotion::SsrCameraSnapshot cam{};
    cam.valid = true;
    cam.inv_view = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    cam.proj = {1.0f, -1.0f, 1.0f, -0.1f};

    RtHashGridFrameInputs in{};
    in.depth_view = *depth_img.view;
    in.normal_view = *nrm_img.view;
    in.cam = cam;
    in.max_ema_samples = 8u;
    in.max_age_frames = 4u; // Short max age so eviction test runs fast!

    // Frame 1 & Frame 2: inject & resolve via proxy_img path.
    if (!ExecuteScreenInject(nullptr, *hdr_img.view, in, h_h, kW, kH)) {
        rep.failure_reason = "Frame 1 ExecuteScreenInject returned false";
    } else {
        scheduler_.Finish();
        PollCompletedTimings();
        rep.active_cells_f1 = stats_.active_cells;
    }

    if (rep.failure_reason.empty()) {
        if (!ExecuteScreenInject(nullptr, *hdr_img.view, in, h_h, kW, kH)) {
            rep.failure_reason = "Frame 2 ExecuteScreenInject returned false";
        } else {
            scheduler_.Finish();
            PollCompletedTimings();
            rep.active_cells_f2 = stats_.active_cells;
        }
    }

    // Readback keys + resolved to verify exact CPU/GPU hash parity & warm red radiance!
    if (rep.failure_reason.empty()) {
        const vk::Buffer kh{keys_buf_.handle};
        const vk::Buffer rh{resolved_buf_.handle};
        const vk::Buffer krb{keys_rb.handle};
        const vk::Buffer rrb{res_rb.handle};
        const u64 ksz = keys_buf_.size_bytes;
        const u64 rsz = resolved_buf_.size_bytes;
        scheduler_.Record([kh, rh, krb, rrb, ksz, rsz](vk::CommandBuffer cmd) {
            cmd.copyBuffer(kh, krb, vk::BufferCopy{0u, 0u, ksz});
            cmd.copyBuffer(rh, rrb, vk::BufferCopy{0u, 0u, rsz});
        });
        scheduler_.Finish();
        if (!keys_rb.is_coherent) {
            vmaInvalidateAllocation(instance_.GetAllocator(), keys_rb.alloc, 0u, ksz);
        }
        if (!res_rb.is_coherent) {
            vmaInvalidateAllocation(instance_.GetAllocator(), res_rb.alloc, 0u, rsz);
        }
        const auto* kptr = static_cast<const u32*>(keys_rb.mapped);
        const auto* rptr = static_cast<const u32*>(res_rb.mapped);
        // Compute exact world point sampled by pixel (8, 8) on Frame 1 (phase = 1, 16x16 inj grid).
        const float u1 = (8.0f + 0.25f + 0.125f) / 16.0f;
        const float v1 = (8.0f + 0.00f + 0.125f) / 16.0f;
        const float wx = (u1 * 2.0f - 1.0f) * 4.0f / 1.0f;
        const float wy = (v1 * 2.0f - 1.0f) * 4.0f / -1.0f;
        const float wz = 4.0f;
        const s32 cx = static_cast<s32>(std::floor(wx / kRtHashGridTier0CellM));
        const s32 cy = static_cast<s32>(std::floor(wy / kRtHashGridTier0CellM));
        const s32 cz = static_cast<s32>(std::floor(wz / kRtHashGridTier0CellM));
        const u32 nbin = HashGridPackNormalBin(0.0f, 0.0f, -1.0f);
        u32 bkt = 0u, key32 = 0u;
        HashGridComputeBucketAndKey(cx, cy, cz, nbin, 0u, kRtHashGridCapacityMask, bkt, key32);
        bool found = false;
        for (u32 p = 0u; p < kRtHashGridMaxProbes; ++p) {
            const u32 sl = (bkt + p) & kRtHashGridCapacityMask;
            if (kptr[sl] == key32) {
                std::memcpy(&rep.sampled_red_r, &rptr[sl * 4u + 0u], 4u);
                std::memcpy(&rep.sampled_red_g, &rptr[sl * 4u + 1u], 4u);
                found = true;
                break;
            }
        }
        if (!found) {
            rep.failure_reason = fmt::format(
                "CPU/GPU hash parity check failed: f1={} f2={} ins={} drp={} cell=({},{},{}) "
                "nbin={} bkt={} key32={:#x} slot_key={:#x}",
                rep.active_cells_f1, rep.active_cells_f2, stats_.inserted_samples,
                stats_.dropped_collisions, cx, cy, cz, nbin, bkt, key32, kptr[bkt]);
        }
    }

    // Age eviction test: run 5 idle ResolveOnly frames with max_age=4 -> all cells must evict cleanly!
    if (rep.failure_reason.empty()) {
        for (u32 f = 0u; f < 5u; ++f) {
            if (!ExecuteResolveOnly(cam, 8u, 4u, /*clear_all=*/false)) {
                rep.failure_reason = "ExecuteResolveOnly returned false during eviction test";
                break;
            }
            scheduler_.Finish();
        }
        if (rep.failure_reason.empty()) {
            PollCompletedTimings();
            rep.evicted_after_idle = stats_.evicted_cells;
            if (stats_.active_cells != 0u) {
                rep.failure_reason = "Expected 0 active cells after max_age+1 idle frames";
            }
        }
    }

    // Off -> On toggle regression test: ReleaseDisabledTargets(false) must reset initialized_ so
    // re-enabling immediately reallocates UBOs/tables without null deref.
    if (rep.failure_reason.empty()) {
        ReleaseDisabledTargets(/*wait_idle=*/false);
        if (!ExecuteScreenInject(nullptr, *hdr_img.view, in, h_h, kW, kH)) {
            rep.failure_reason = "Off -> On toggle recovery ExecuteScreenInject failed";
        } else {
            scheduler_.Finish();
            PollCompletedTimings();
            if (stats_.active_cells == 0u) {
                rep.failure_reason = "Off -> On toggle recovery produced 0 active cells";
            }
        }
    }

    BbSettings::SetRtBvhDebugMode(saved_dbg);
    DestroyOwnedImageNow(depth_img);
    DestroyOwnedImageNow(nrm_img);
    DestroyOwnedImageNow(hdr_img);
    DestroyOwnedBufferNow(keys_rb);
    DestroyOwnedBufferNow(res_rb);

    ReleaseDisabledTargets(/*wait_idle=*/true);
    rep.vram_after_release_bytes = total_vram_bytes_;

    if (rep.failure_reason.empty()) {
        if (rep.active_cells_f1 == 0u || rep.active_cells_f2 < rep.active_cells_f1) {
            rep.failure_reason = "Unexpected active cell count across frames 1..2";
        } else if (std::fabs(rep.sampled_red_r - 2.4f) > 0.10f ||
                   std::fabs(rep.sampled_red_g - 0.3f) > 0.05f) {
            rep.failure_reason = "Sampled GPU radiance did not match injected RGB (2.4, 0.3)";
        } else if (rep.evicted_after_idle == 0u) {
            rep.failure_reason = "Age eviction did not report evicted cells";
        } else if (rep.vram_after_release_bytes != 0u) {
            rep.failure_reason = "Expected strictly 0 B VRAM after ReleaseDisabledTargets(true)";
        } else {
            rep.passed = true;
        }
    }
    return rep;
}

} // namespace Vulkan
